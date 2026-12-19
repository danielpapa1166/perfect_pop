/* Actual UART service with a timed capture/serial adapter. The separate PDM
 * suite exercises the real DMA conversion and live queue. Emit wire fixtures
 * for the independent Python receiver, including full 30-second streams. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include "../../Core/Src/pp_uart.c"

typedef enum {
    LIMIT, MANUAL, STOP_WAITING, NO_HOST, DISCONNECTED, CAPTURE_OVERRUN,
    DMA_START_ERROR, DMA_TIMEOUT, LIVE_NOTIFY_ERROR, LIVE_WORKER_ERROR, WAIT_UART_ERROR
} test_mode_t;
static test_mode_t mode;
static UART_HandleTypeDef uart;
static jmp_buf finished;
static FILE *wire;
static uint32_t flags_pending, ticks, started_at, consumed, irq_mask, ipsr;
static uint32_t starts, rx_position, last_heartbeat;
static int requested, reserved, fail_notify;
static pdm_live_status_t capture;
static pdm_recording_status_t stored;

uint32_t test_get_primask(void) { return irq_mask; }
void test_disable_irq(void) { irq_mask = 1U; }
void test_set_primask(uint32_t value) { irq_mask = value; }
uint32_t test_get_ipsr(void) { return ipsr; }
void test_memory_barrier(void) {}
osThreadId_t osThreadGetId(void) { return &uart; }
uint32_t osKernelGetTickFreq(void) { return 1000U; }
uint32_t HAL_GetTick(void) { return ticks; }

pdm_recording_result_t pdm_recording_acquire_buffer(pdm_recording_view_t *view)
{ (void)view; assert(!"Live must not lease SDRAM"); return PDM_RECORDING_BUSY; }
void pdm_recording_release_buffer(void) { assert(!"Live must not release SDRAM"); }
pdm_recording_status_t pdm_recording_get_status(void) { return stored; }
pdm_live_status_t pdm_live_get_status(void) { return capture; }
pdm_recording_result_t pdm_live_reserve(void (*notify)(void))
{
    assert(!reserved && notify == live_data_ready);
    reserved = 1;
    capture = (pdm_live_status_t){ .state = PDM_RECORDING_WAITING_HOST };
    consumed = 0U;
    return PDM_RECORDING_OK;
}
pdm_recording_result_t pdm_live_start(void)
{
    assert(reserved && uartUploadStatus.host_ready && starts == 0U);
    assert(capture.sample_count == 0U);
    starts++;
    started_at = ticks;
    stored.pending_command = PDM_RECORDING_COMMAND_START_LIVE;
    return PDM_RECORDING_OK;
}
pdm_recording_result_t pdm_live_stop(void)
{
    if (stored.pending_command) return PDM_RECORDING_BUSY;
    if (capture.state == PDM_RECORDING_ACTIVE) capture.state = PDM_RECORDING_STOPPED;
    return PDM_RECORDING_OK;
}
pdm_recording_result_t pdm_live_release(void)
{
    if (stored.pending_command || capture.state == PDM_RECORDING_ACTIVE) return PDM_RECORDING_BUSY;
    reserved = 0;
    return PDM_RECORDING_OK;
}
uint32_t pdm_live_read(int16_t *samples, uint32_t capacity)
{
    uint32_t count = capture.sample_count - consumed;
    if (count > capacity) count = capacity;
    /* Deliberately return small reads before the first full UART packet. */
    if (count > 137U) count = 137U;
    for (uint32_t i = 0U; i < count; i++)
        samples[i] = (int16_t)((int32_t)((consumed + i) % 65536U) - 32768);
    consumed += count;
    return count;
}

uint32_t osThreadFlagsSet(osThreadId_t thread, uint32_t flags)
{
    assert(thread == &uart && !irq_mask);
    if (fail_notify && flags == UART_UPLOAD_REQUEST) { fail_notify = 0; return osFlagsError; }
    flags_pending |= flags;
    return flags_pending;
}
uint32_t osThreadFlagsClear(uint32_t flags)
{
    const uint32_t previous = flags_pending;
    flags_pending &= ~flags;
    return previous;
}

static void host_ready(uint32_t id, int corrupt)
{
    uint8_t frame[20];
    assert(pp_uart_upload_frame(frame, PP_UART_HOST_READY, id, 0U, 0U) == sizeof(frame));
    if (corrupt) frame[19] ^= 1U;
    for (uint32_t i = 0U; i < sizeof(frame); i++) {
        m_rx_dma[rx_position++] = frame[i];
        if (rx_position == 32U || rx_position == 64U)
            HAL_UARTEx_RxEventCallback(&uart, (uint16_t)rx_position);
        rx_position %= sizeof(m_rx_dma);
    }
    if (rx_position != 0U && rx_position != 32U)
        HAL_UARTEx_RxEventCallback(&uart, (uint16_t)rx_position);
}

static void advance(uint32_t milliseconds)
{
    ticks += milliseconds;
    if (mode == WAIT_UART_ERROR && uartUploadStatus.state == UART_UPLOAD_WAITING_HOST &&
        !uartUploadStatus.host_ready && ticks >= 10U) {
        uart.ErrorCode = 0x40U;
        HAL_UART_ErrorCallback(&uart);
    }
    if (stored.pending_command) {
        stored.pending_command = PDM_RECORDING_COMMAND_NONE;
        capture.state = PDM_RECORDING_ACTIVE;
    }
    if (capture.state == PDM_RECORDING_ACTIVE) {
        uint32_t count = ((ticks - started_at) * 48U / H_AUDIO_LEN) * H_AUDIO_LEN;
        if (count > AUDIO_RECORDING_SAMPLE_COUNT) count = AUDIO_RECORDING_SAMPLE_COUNT;
        capture.sample_count = count;
        if (count - consumed > AUDIO_LIVE_QUEUE_SAMPLES) {
            assert(mode == DMA_TIMEOUT);
            capture.sample_count = consumed + AUDIO_LIVE_QUEUE_SAMPLES;
            capture.state = PDM_RECORDING_OVERRUN;
            capture.overrun_count = 1U;
        }
        if (count == AUDIO_RECORDING_SAMPLE_COUNT) capture.state = PDM_RECORDING_COMPLETE;
        if (mode == CAPTURE_OVERRUN && count >= 2000U) {
            capture.state = PDM_RECORDING_OVERRUN;
            capture.overrun_count = 1U;
        }
        if (mode == MANUAL && count >= 1020U) assert(uart_live_stop() == UART_UPLOAD_OK);
    }
    if (uartUploadStatus.host_ready && mode != DISCONNECTED && ticks - last_heartbeat >= 500U) {
        host_ready(uartUploadStatus.transfer_id, 0);
        last_heartbeat = ticks;
    }
}

uint32_t osThreadFlagsWait(uint32_t flags, uint32_t options, uint32_t timeout)
{
    assert(options == osFlagsWaitAny && !irq_mask);
    if (flags == (UART_TX_DONE | UART_TX_ERROR)) {
        assert(timeout == 1000U);
        if (!(flags_pending & flags)) { advance(1000U); return osFlagsError; }
        return osThreadFlagsClear(flags) & flags;
    }
    if (flags != UART_UPLOAD_REQUEST) {
        assert(timeout <= 100U);
        advance(1U);
        return flags_pending & flags ? osThreadFlagsClear(flags) & flags : osFlagsError;
    }
    assert(timeout == osWaitForever);
    if (flags_pending & flags) return osThreadFlagsClear(flags) & flags;
    if (requested) longjmp(finished, 1);
    requested = 1;
    ipsr = 1U;
    assert(uart_live_start() == UART_UPLOAD_INVALID_CONTEXT);
    ipsr = 0U;
    fail_notify = mode == LIVE_NOTIFY_ERROR;
    const uart_upload_result_t expected = fail_notify ? UART_UPLOAD_REQUEST_ERROR : UART_UPLOAD_OK;
    assert(uart_live_start() == expected);
    if (mode == LIVE_NOTIFY_ERROR) longjmp(finished, 1);
    assert(uart_upload_recording() == UART_UPLOAD_BUSY);
    if (mode == STOP_WAITING) assert(uart_live_stop() == UART_UPLOAD_OK);
    if (mode == LIVE_WORKER_ERROR) { flags_pending = 0U; return osFlagsError; }
    return osThreadFlagsClear(flags) & flags;
}
int osDelay(uint32_t ticks_delay)
{ assert(ticks_delay == 1U && mode == LIVE_WORKER_ERROR); longjmp(finished, 1); return 0; }

HAL_StatusTypeDef HAL_UARTEx_ReceiveToIdle_DMA(UART_HandleTypeDef *handle, uint8_t *data, uint16_t size)
{ assert(handle == &uart && data == m_rx_dma && size == 64U); return HAL_OK; }
uint32_t HAL_UART_GetError(UART_HandleTypeDef *handle) { return handle->ErrorCode; }
HAL_StatusTypeDef HAL_UART_AbortTransmit(UART_HandleTypeDef *handle)
{ assert(handle == &uart); return HAL_OK; }
HAL_StatusTypeDef HAL_UART_Transmit_DMA(UART_HandleTypeDef *handle, uint8_t *data, uint16_t size)
{
    assert(handle == &uart && data == m_tx_buffer);
    if (data[5] == PP_UART_UPLOAD_DATA) {
        if (mode == DMA_START_ERROR) return HAL_ERROR;
        if (mode == DMA_TIMEOUT) return HAL_OK;
    }
    assert(fwrite(data, 1U, size, wire) == size);
    advance(((uint32_t)size * 10U + 1499U) / 1500U);
    if (data[5] == PP_UART_UPLOAD_CONFIG && mode != NO_HOST && mode != STOP_WAITING &&
        mode != WAIT_UART_ERROR) {
        host_ready(uartUploadStatus.transfer_id + 1U, 0);
        host_ready(uartUploadStatus.transfer_id, 1);
        assert(!uartUploadStatus.host_ready);
        host_ready(uartUploadStatus.transfer_id, 0);
        assert(uartUploadStatus.host_ready);
        last_heartbeat = ticks;
    }
    HAL_UART_TxCpltCallback(handle);
    return HAL_OK;
}
HAL_StatusTypeDef HAL_UART_Transmit(UART_HandleTypeDef *handle, uint8_t *data,
                                   uint16_t size, uint32_t timeout)
{
    assert(handle == &uart && timeout == 100U && data[5] == PP_UART_UPLOAD_ABORT);
    assert(fwrite(data, 1U, size, wire) == size);
    return HAL_OK;
}

static void run(test_mode_t selected)
{
    mode = selected;
    flags_pending = ticks = consumed = irq_mask = ipsr = starts = rx_position = 0U;
    requested = reserved = fail_notify = 0;
    m_ready = 0U;
    m_owner = UART_OWNER_NONE;
    uart.ErrorCode = 0U;
    uartUploadStatus = (uart_upload_status_t){0};
    capture = (pdm_live_status_t){0};
    stored = (pdm_recording_status_t){ .state = PDM_RECORDING_STOPPED, .sample_count = 8U };
    assert(uart_live_start() == UART_UPLOAD_NOT_READY);
    if (setjmp(finished) == 0) {
        (void)exec_uart_task(&uart);
        assert(!"UART task returned");
    }
    assert(!reserved && m_owner == UART_OWNER_NONE && !stored.pending_command);
    assert(stored.state == PDM_RECORDING_STOPPED && stored.sample_count == 8U);
    if (mode <= STOP_WAITING) {
        assert(uartUploadStatus.state == UART_UPLOAD_COMPLETE);
        assert(uartUploadStatus.sent_samples == capture.sample_count && consumed == capture.sample_count);
        if (mode == LIMIT) assert(consumed == AUDIO_RECORDING_SAMPLE_COUNT);
        if (mode == MANUAL) assert(consumed > 512U && consumed < AUDIO_RECORDING_SAMPLE_COUNT);
        if (mode == STOP_WAITING) assert(starts == 0U && consumed == 0U);
    }
    else {
        assert(uartUploadStatus.state == UART_UPLOAD_ERROR);
        if (mode == NO_HOST || mode == DISCONNECTED) assert(uartUploadStatus.error == UART_UPLOAD_ERROR_HOST_TIMEOUT);
        if (mode == NO_HOST) assert(starts == 0U && capture.sample_count == 0U);
        if (mode == CAPTURE_OVERRUN) assert(uartUploadStatus.error == UART_UPLOAD_ERROR_CAPTURE);
        if (mode == DMA_START_ERROR) assert(uartUploadStatus.error == UART_UPLOAD_ERROR_TX_START);
        if (mode == DMA_TIMEOUT) assert(uartUploadStatus.error == UART_UPLOAD_ERROR_TX_TIMEOUT);
        if (mode == LIVE_NOTIFY_ERROR || mode == LIVE_WORKER_ERROR)
            assert(uartUploadStatus.error == UART_UPLOAD_ERROR_RTOS);
        if (mode == WAIT_UART_ERROR) {
            assert(uartUploadStatus.error == UART_UPLOAD_ERROR_UART);
            assert(starts == 0U && uartUploadStatus.hal_error == 0x40U);
        }
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2 && (wire = fopen(argv[1], "wb")) != NULL);
    for (test_mode_t selected = LIMIT; selected <= WAIT_UART_ERROR; selected++) run(selected);
    run(LIMIT); /* Retry after failures; no stale packet data or READY state. */
    assert(fclose(wire) == 0);
    puts("PASS: live UART handshake, RX DMA wrap, 30s/Stop/drain/retry, timeouts and errors");
    return 0;
}
