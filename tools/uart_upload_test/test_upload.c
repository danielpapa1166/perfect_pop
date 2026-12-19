/* Test the actual UART worker, DMA staging/ownership, errors and wire format.
 * Emit its packets for the independent Python WAV receiver to validate. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include "../../Core/Src/pp_uart.c"

typedef enum {
    STOPPED_OK, COMPLETE_OK, REPEATED, TX_START_FAIL, TX_TIMEOUT,
    TX_IRQ_ERROR, TX_ABORT_FAIL, NOTIFY_FAIL, WORKER_FAIL
} test_mode_t;
static test_mode_t mode;
static UART_HandleTypeDef uart, other_uart;
static FILE *wire;
static jmp_buf task_finished;
static uint32_t flags_pending, requests, acquired, released, irq_mask, ipsr;
static int fail_notify;
int16_t pdmRecordingBuffer[AUDIO_RECORDING_SAMPLE_COUNT];
volatile pdm_recording_status_t pdmRecordingStatus;

uint32_t test_get_primask(void) { return irq_mask; }
void test_disable_irq(void) { irq_mask = 1U; }
void test_set_primask(uint32_t value) { irq_mask = value; }
uint32_t test_get_ipsr(void) { return ipsr; }
void test_memory_barrier(void) {}
osThreadId_t osThreadGetId(void) { return &uart; }
uint32_t osKernelGetTickFreq(void) { return 1000U; }
uint32_t HAL_GetTick(void) { return 0U; }
HAL_StatusTypeDef HAL_UARTEx_ReceiveToIdle_DMA(UART_HandleTypeDef *handle, uint8_t *data, uint16_t size)
{
    assert(handle == &uart && data == m_rx_dma && size == sizeof(m_rx_dma));
    return HAL_OK;
}
/* Live is exercised separately against the real capture task/queue. */
pdm_recording_result_t pdm_live_reserve(void (*notify)(void)) { (void)notify; return PDM_RECORDING_BUSY; }
pdm_recording_result_t pdm_live_start(void) { return PDM_RECORDING_INVALID_STATE; }
pdm_recording_result_t pdm_live_stop(void) { return PDM_RECORDING_OK; }
pdm_recording_result_t pdm_live_release(void) { return PDM_RECORDING_OK; }
pdm_live_status_t pdm_live_get_status(void) { return (pdm_live_status_t){0}; }
pdm_recording_status_t pdm_recording_get_status(void) { return pdmRecordingStatus; }
uint32_t pdm_live_read(int16_t *samples, uint32_t capacity)
{ (void)samples; (void)capacity; return 0U; }

pdm_recording_result_t pdm_recording_acquire_buffer(pdm_recording_view_t *view)
{
    if (pdmRecordingStatus.buffer_in_use || pdmRecordingStatus.state == PDM_RECORDING_ACTIVE)
        return PDM_RECORDING_BUSY;
    if (!pdmRecordingStatus.sample_count ||
        (pdmRecordingStatus.state != PDM_RECORDING_COMPLETE &&
         pdmRecordingStatus.state != PDM_RECORDING_STOPPED)) return PDM_RECORDING_INVALID_STATE;
    pdmRecordingStatus.buffer_in_use = 1U;
    view->samples = pdmRecordingBuffer;
    view->status = pdmRecordingStatus;
    acquired++;
    return PDM_RECORDING_OK;
}

void pdm_recording_release_buffer(void)
{
    assert(pdmRecordingStatus.buffer_in_use == 1U);
    pdmRecordingStatus.buffer_in_use = 0U;
    released++;
}

uint32_t osThreadFlagsSet(osThreadId_t thread, uint32_t flags)
{
    assert(thread == &uart && irq_mask == 0U);
    if (fail_notify && flags == UART_UPLOAD_REQUEST) {
        fail_notify = 0;
        return osFlagsError;
    }
    flags_pending |= flags;
    return flags_pending;
}

uint32_t osThreadFlagsClear(uint32_t flags)
{
    const uint32_t previous = flags_pending;
    flags_pending &= ~flags;
    return previous;
}

static void finish(void) { longjmp(task_finished, 1); }

uint32_t osThreadFlagsWait(uint32_t flags, uint32_t options, uint32_t timeout)
{
    assert(options == osFlagsWaitAny && irq_mask == 0U);
    if (flags == (UART_TX_DONE | UART_TX_ERROR)) {
        assert(timeout == 1000U && m_owner == UART_OWNER_UPLOAD);
        return flags_pending ? osThreadFlagsClear(flags) : osFlagsError;
    }
    assert(flags == UART_UPLOAD_REQUEST && timeout == osWaitForever);
    if (flags_pending & UART_UPLOAD_REQUEST) return osThreadFlagsClear(flags);
    if (requests >= (mode == REPEATED ? 2U : 1U)) finish();

    const uint32_t sample_count = pdmRecordingStatus.sample_count;
    const pdm_recording_state_t state = pdmRecordingStatus.state;
    pdmRecordingStatus.sample_count = 0U;
    assert(uart_upload_recording() == UART_UPLOAD_NO_RECORDING);
    pdmRecordingStatus.sample_count = sample_count;
    pdmRecordingStatus.state = PDM_RECORDING_ACTIVE;
    assert(uart_upload_recording() == UART_UPLOAD_BUSY);
    pdmRecordingStatus.state = PDM_RECORDING_OVERRUN;
    assert(uart_upload_recording() == UART_UPLOAD_NO_RECORDING);
    pdmRecordingStatus.state = state;
    ipsr = 1U;
    assert(uart_upload_recording() == UART_UPLOAD_INVALID_CONTEXT);
    ipsr = 0U;

    requests++;
    if (mode == NOTIFY_FAIL) {
        fail_notify = 1;
        assert(uart_upload_recording() == UART_UPLOAD_REQUEST_ERROR);
        finish();
    }
    assert(uart_upload_recording() == UART_UPLOAD_OK);
    assert(pdmRecordingStatus.buffer_in_use == 1U);
    assert(uart_upload_recording() == UART_UPLOAD_BUSY);
    assert(send_uart_int16(pdmRecordingBuffer, 1U) == -1);
    if (mode == WORKER_FAIL) {
        flags_pending = 0U;
        return osFlagsError;
    }
    return osThreadFlagsClear(flags);
}

int osDelay(uint32_t ticks)
{
    assert(ticks == 1U && mode == WORKER_FAIL);
    finish();
    return 0;
}

uint32_t HAL_UART_GetError(UART_HandleTypeDef *handle) { return handle->ErrorCode; }

HAL_StatusTypeDef HAL_UART_AbortTransmit(UART_HandleTypeDef *handle)
{
    assert(handle == &uart);
    return mode == TX_ABORT_FAIL ? HAL_ERROR : HAL_OK;
}

HAL_StatusTypeDef HAL_UART_Transmit_DMA(UART_HandleTypeDef *handle, uint8_t *data, uint16_t size)
{
    assert(handle == &uart && data == m_tx_buffer);
    assert(size <= sizeof(m_tx_buffer));
    const int upload = memcmp(data, PP_UART_UPLOAD_MAGIC, 4U) == 0;
    if (upload) {
        assert(m_owner == UART_OWNER_UPLOAD && pdmRecordingStatus.buffer_in_use == 1U);
        if (data[5] == PP_UART_UPLOAD_DATA) {
            if (mode == TX_START_FAIL) return HAL_ERROR;
            if (mode == TX_TIMEOUT || mode == TX_ABORT_FAIL) return HAL_OK;
            if (mode == TX_IRQ_ERROR) {
                uart.ErrorCode = 0x40U;
                HAL_UART_ErrorCallback(&uart);
                return HAL_OK;
            }
        }
    }
    assert(fwrite(data, 1U, size, wire) == size);
    const uint32_t previous = flags_pending;
    HAL_UART_TxCpltCallback(&other_uart);
    HAL_UART_ErrorCallback(&other_uart);
    assert(flags_pending == previous);
    HAL_UART_TxCpltCallback(&uart);
    return HAL_OK;
}

HAL_StatusTypeDef HAL_UART_Transmit(UART_HandleTypeDef *handle, uint8_t *data,
                                   uint16_t size, uint32_t timeout)
{
    assert(handle == &uart && timeout == 100U);
    assert(data[5] == PP_UART_UPLOAD_ABORT);
    assert(fwrite(data, 1U, size, wire) == size);
    return HAL_OK;
}

static void run(test_mode_t selected)
{
    mode = selected;
    flags_pending = requests = acquired = released = irq_mask = ipsr = 0U;
    fail_notify = 0;
    m_uart = NULL;
    m_ready = 0U;
    m_owner = UART_OWNER_NONE;
    m_next_transfer_id = 0U;
    uart.ErrorCode = 0U;
    uartUploadStatus = (uart_upload_status_t){0};
    pdmRecordingStatus = (pdm_recording_status_t){
        .state = selected == COMPLETE_OK ? PDM_RECORDING_COMPLETE : PDM_RECORDING_STOPPED,
        .sample_count = selected == COMPLETE_OK ? AUDIO_RECORDING_SAMPLE_COUNT : 1025U,
    };
    assert(uart_upload_recording() == UART_UPLOAD_NOT_READY);
    if (setjmp(task_finished) == 0) {
        (void)exec_uart_task(&uart);
        assert(!"UART worker unexpectedly returned");
    }
    assert(acquired == released && pdmRecordingStatus.buffer_in_use == 0U);
    assert(m_owner == UART_OWNER_NONE);
    const uart_upload_status_t status = uart_upload_get_status();
    if (mode <= REPEATED) {
        assert(status.state == UART_UPLOAD_COMPLETE);
        assert(status.sent_samples == pdmRecordingStatus.sample_count);
        assert(status.total_samples == pdmRecordingStatus.sample_count);
        assert(status.error == UART_UPLOAD_ERROR_NONE);
        assert(acquired == (mode == REPEATED ? 2U : 1U));
    }
    else {
        assert(status.state == UART_UPLOAD_ERROR && acquired == 1U);
        assert(status.sent_samples == 0U);
        if (mode == TX_START_FAIL) assert(status.error == UART_UPLOAD_ERROR_TX_START);
        if (mode == TX_TIMEOUT) assert(status.error == UART_UPLOAD_ERROR_TX_TIMEOUT);
        if (mode == TX_IRQ_ERROR) {
            assert(status.error == UART_UPLOAD_ERROR_UART && status.hal_error == 0x40U);
        }
        if (mode == TX_ABORT_FAIL) {
            assert(status.error == UART_UPLOAD_ERROR_TX_ABORT);
            assert(uart_upload_recording() == UART_UPLOAD_NOT_READY);
        }
        if (mode == NOTIFY_FAIL || mode == WORKER_FAIL) assert(status.error == UART_UPLOAD_ERROR_RTOS);
    }
    /* Retained samples are never modified by successful/failed/repeated uploads. */
    for (uint32_t i = 0U; i < AUDIO_RECORDING_SAMPLE_COUNT; i++) {
        assert(pdmRecordingBuffer[i] == (int16_t)((int32_t)(i % 65536U) - 32768));
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    wire = fopen(argv[1], "wb");
    assert(wire != NULL);
    assert((pp_uart_crc32_update(UINT32_MAX, (const uint8_t *)"123456789", 9U) ^ UINT32_MAX)
           == 0xCBF43926U);
    for (uint32_t i = 0U; i < AUDIO_RECORDING_SAMPLE_COUNT; i++) {
        pdmRecordingBuffer[i] = (int16_t)((int32_t)(i % 65536U) - 32768);
    }
    for (test_mode_t selected = STOPPED_OK; selected <= WORKER_FAIL; selected++) run(selected);
    mode = STOPPED_OK;
    int16_t legacy[300] = {0};
    assert(send_uart_int16(legacy, 300U) == 1);
    assert(m_owner == UART_OWNER_NONE);
    assert(exec_uart_task(NULL) == -1);
    assert(fclose(wire) == 0);
    puts("PASS: UART upload, wire frames, repeated sends, leases, errors and legacy serialization");
    return 0;
}
