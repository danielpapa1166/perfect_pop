/*
 * UART diagnostic frames, buffered audio upload and live audio streaming.
 * The UART task owns transfers; live capture waits for host readiness.
 */
#include "pp_uart.h"
#include "pp_uart_protocol.h"
#include "pp_pdm.h"
#include "cmsis_os2.h"
#include <string.h>

#define UART_TX_MAX_SIZE 1024U
#define UART_UPLOAD_REQUEST 1U
#define UART_TX_DONE 2U
#define UART_TX_ERROR 4U
#define UART_TX_TIMEOUT_MS 1000U
#define UART_LIVE_DATA 8U
#define UART_LIVE_STOP 16U
#define UART_HOST_READY 32U
#define UART_HOST_START_TIMEOUT_MS 5000U
#define UART_HOST_TIMEOUT_MS 2000U

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "Upload PCM is little endian");
_Static_assert(AUDIO_LIVE_PACKET_SAMPLES > 0U &&
               AUDIO_LIVE_PACKET_SAMPLES * sizeof(int16_t) <= PP_UART_UPLOAD_AUDIO_BYTES,
               "Live packet must fit the UART PCM payload");

typedef enum { UART_OWNER_NONE, UART_OWNER_LEGACY, UART_OWNER_UPLOAD } uart_owner_t;

static UART_HandleTypeDef *m_uart;
static osThreadId_t m_uart_thread;
static volatile uint8_t m_ready;
static volatile uart_owner_t m_owner;
static volatile uint32_t m_hal_error;
static uint32_t m_next_transfer_id;
static pdm_recording_view_t m_upload_view;
static volatile uint8_t m_live_stop_requested;
static volatile uint32_t m_host_seen;
static uint8_t m_rx_dma[64] __attribute__((section(".dma_buffer"), aligned(32)));
static uint16_t m_rx_position;
static uint8_t m_rx_frame[20];
static uint32_t m_rx_count;

static void live_data_ready(void)
{
    (void)osThreadFlagsSet(m_uart_thread, UART_LIVE_DATA);
}

/* DMA cannot read DTCM. All legacy/upload packets use this SRAM staging buffer. */
static uint8_t m_tx_buffer[PP_UART_UPLOAD_FRAME_SIZE]
    __attribute__((section(".dma_buffer"), aligned(32)));
volatile uart_upload_status_t uartUploadStatus;

static uint32_t uart_lock(void)
{
    const uint32_t mask = __get_PRIMASK();
    __disable_irq();
    return mask;
}

uart_upload_status_t uart_upload_get_status(void)
{
    const uint32_t mask = uart_lock();
    const uart_upload_status_t status = uartUploadStatus;
    __set_PRIMASK(mask);
    return status;
}

static uart_upload_result_t request_transfer(int live)
{
    if (__get_IPSR() != 0U) return UART_UPLOAD_INVALID_CONTEXT;
    const uint32_t mask = uart_lock();
    if (m_ready == 0U) {
        __set_PRIMASK(mask);
        return UART_UPLOAD_NOT_READY;
    }
    if (m_owner != UART_OWNER_NONE) {
        __set_PRIMASK(mask);
        return UART_UPLOAD_BUSY;
    }
    m_owner = UART_OWNER_UPLOAD;
    __set_PRIMASK(mask);

    const pdm_recording_result_t acquired = live
        ? pdm_live_reserve(live_data_ready) : pdm_recording_acquire_buffer(&m_upload_view);
    if (acquired != PDM_RECORDING_OK) {
        const uint32_t release_mask = uart_lock();
        m_owner = UART_OWNER_NONE;
        __set_PRIMASK(release_mask);
        if (acquired == PDM_RECORDING_NOT_READY) return UART_UPLOAD_NOT_READY;
        if (acquired == PDM_RECORDING_BUSY) return UART_UPLOAD_BUSY;
        return UART_UPLOAD_NO_RECORDING;
    }

    const uint32_t status_mask = uart_lock();
    uartUploadStatus = (uart_upload_status_t) {
        .state = UART_UPLOAD_QUEUED,
        .transfer_id = ++m_next_transfer_id,
        .total_samples = live ? AUDIO_RECORDING_SAMPLE_COUNT : m_upload_view.status.sample_count,
        .live = (uint8_t)live,
    };
    m_live_stop_requested = 0U;
    m_host_seen = 0U;
    __set_PRIMASK(status_mask);
    __DMB();
    if ((osThreadFlagsSet(m_uart_thread, UART_UPLOAD_REQUEST) & osFlagsError) != 0U) {
        if (live) (void)pdm_live_release();
        else pdm_recording_release_buffer();
        const uint32_t release_mask = uart_lock();
        uartUploadStatus.state = UART_UPLOAD_ERROR;
        uartUploadStatus.error = UART_UPLOAD_ERROR_RTOS;
        m_owner = UART_OWNER_NONE;
        __set_PRIMASK(release_mask);
        return UART_UPLOAD_REQUEST_ERROR;
    }
    return UART_UPLOAD_OK;
}

uart_upload_result_t uart_upload_recording(void) { return request_transfer(0); }
uart_upload_result_t uart_live_start(void) { return request_transfer(1); }

uart_upload_result_t uart_live_stop(void)
{
    if (__get_IPSR() != 0U) return UART_UPLOAD_INVALID_CONTEXT;
    const uint32_t mask = uart_lock();
    const int active = m_owner == UART_OWNER_UPLOAD && uartUploadStatus.live;
    if (active) {
        m_live_stop_requested = 1U;
        uartUploadStatus.state = UART_UPLOAD_STOPPING;
    }
    __set_PRIMASK(mask);
    if (active && (osThreadFlagsSet(m_uart_thread, UART_LIVE_STOP) & osFlagsError) != 0U)
        return UART_UPLOAD_REQUEST_ERROR;
    return UART_UPLOAD_OK;
}

/* Host READY frames are fixed-size/empty. RX runs in the existing circular
 * DMA stream, with idle/half/full callbacks, rather than one IRQ per byte. */
static void receive_host_byte(uint8_t byte)
{
    if (m_rx_count == sizeof(m_rx_frame)) {
        memmove(m_rx_frame, m_rx_frame + 1U, sizeof(m_rx_frame) - 1U);
        m_rx_count--;
    }
    m_rx_frame[m_rx_count++] = byte;
    if (m_rx_count != sizeof(m_rx_frame) || memcmp(m_rx_frame, PP_UART_UPLOAD_MAGIC, 4U) ||
        m_rx_frame[4] != PP_UART_UPLOAD_VERSION || m_rx_frame[5] != PP_UART_HOST_READY ||
        m_rx_frame[6] || m_rx_frame[7]) return;
    const uint32_t crc = pp_uart_crc32_update(UINT32_MAX, m_rx_frame + 4U, 12U) ^ UINT32_MAX;
    if (crc != pp_uart_get_u32(m_rx_frame + 16U)) return;
    if (m_owner == UART_OWNER_UPLOAD && uartUploadStatus.live &&
        pp_uart_get_u32(m_rx_frame + 8U) == uartUploadStatus.transfer_id) {
        m_host_seen = HAL_GetTick();
        uartUploadStatus.host_ready = 1U;
        (void)osThreadFlagsSet(m_uart_thread, UART_HOST_READY);
    }
}

void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t size)
{
    if (huart != m_uart || size == 0U || size > sizeof(m_rx_dma)) return;
    if (size < m_rx_position) {
        for (uint16_t i = m_rx_position; i < sizeof(m_rx_dma); i++) receive_host_byte(m_rx_dma[i]);
        m_rx_position = 0U;
    }
    for (uint16_t i = m_rx_position; i < size; i++) receive_host_byte(m_rx_dma[i]);
    m_rx_position = size % sizeof(m_rx_dma);
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart != m_uart) return;
    if (m_owner == UART_OWNER_UPLOAD) {
        (void)osThreadFlagsSet(m_uart_thread, UART_TX_DONE);
    }
    else if (m_owner == UART_OWNER_LEGACY) {
        m_owner = UART_OWNER_NONE;
    }
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart != m_uart) return;
    m_hal_error = HAL_UART_GetError(huart);
    if (m_owner == UART_OWNER_UPLOAD) {
        (void)osThreadFlagsSet(m_uart_thread, UART_TX_ERROR);
    }
    else if (m_owner == UART_OWNER_LEGACY) {
        m_owner = UART_OWNER_NONE;
    }
    if (HAL_UARTEx_ReceiveToIdle_DMA(m_uart, m_rx_dma, sizeof(m_rx_dma)) == HAL_OK) {
        m_rx_position = 0U;
        m_rx_count = 0U;
    }
}

static int upload_tx_failed(uart_upload_error_t error)
{
    uartUploadStatus.error = error;
    uartUploadStatus.hal_error = m_hal_error;
    /* Do not reuse the staging buffer if DMA could still be reading it. */
    if (HAL_UART_AbortTransmit(m_uart) != HAL_OK) {
        uartUploadStatus.error = UART_UPLOAD_ERROR_TX_ABORT;
        m_ready = 0U;
    }
    return -1;
}

static int upload_send_frame(uint8_t type, uint32_t sequence, uint16_t payload_size)
{
    const size_t size = pp_uart_upload_frame(m_tx_buffer, type,
        uartUploadStatus.transfer_id, sequence, payload_size);
    (void)osThreadFlagsClear(UART_TX_DONE | UART_TX_ERROR);
    m_hal_error = HAL_UART_ERROR_NONE;
    __DMB();
    if (size == 0U || HAL_UART_Transmit_DMA(m_uart, m_tx_buffer, (uint16_t)size) != HAL_OK) {
        m_hal_error = HAL_UART_GetError(m_uart);
        return upload_tx_failed(UART_UPLOAD_ERROR_TX_START);
    }

    uint32_t ticks = (uint32_t)(((uint64_t)osKernelGetTickFreq() *
                                UART_TX_TIMEOUT_MS + 999U) / 1000U);
    if (ticks == 0U) ticks = 1U;
    const uint32_t flags = osThreadFlagsWait(
        UART_TX_DONE | UART_TX_ERROR, osFlagsWaitAny, ticks);
    if ((flags & osFlagsError) != 0U || (flags & UART_TX_DONE) == 0U) {
        return upload_tx_failed((flags & osFlagsError) == 0U &&
                                (flags & UART_TX_ERROR) != 0U
            ? UART_UPLOAD_ERROR_UART : UART_UPLOAD_ERROR_TX_TIMEOUT);
    }
    if ((flags & UART_TX_ERROR) != 0U) return upload_tx_failed(UART_UPLOAD_ERROR_UART);
    return 0;
}

static void fill_config(uint32_t samples, uint32_t reason, uint32_t overruns)
{
    uint8_t *payload = m_tx_buffer + PP_UART_UPLOAD_HEADER_SIZE;
    pp_uart_put_u32(payload, AUDIO_SAMPLE_RATE_HZ);
    pp_uart_put_u16(payload + 4U, 16U);
    pp_uart_put_u16(payload + 6U, 1U);
    pp_uart_put_u32(payload + 8U, samples);
    pp_uart_put_u32(payload + 12U, samples * sizeof(int16_t));
    pp_uart_put_u32(payload + 16U, PP_UART_UPLOAD_PCM_S16LE);
    pp_uart_put_u32(payload + 20U, reason);
    pp_uart_put_u32(payload + 24U, overruns);
}

static void send_abort(uint32_t sequence, uint32_t bytes)
{
    if (!m_ready) return;
    uint8_t *payload = m_tx_buffer + PP_UART_UPLOAD_HEADER_SIZE;
    pp_uart_put_u32(payload, uartUploadStatus.error);
    pp_uart_put_u32(payload + 4U, bytes);
    const size_t size = pp_uart_upload_frame(m_tx_buffer, PP_UART_UPLOAD_ABORT,
        uartUploadStatus.transfer_id, sequence, 8U);
    (void)HAL_UART_Transmit(m_uart, m_tx_buffer, (uint16_t)size, 100U);
}

static int live_wait(uint32_t milliseconds)
{
    uint32_t ticks = (uint32_t)(((uint64_t)osKernelGetTickFreq() * milliseconds + 999U) / 1000U);
    if (!ticks) ticks = 1U;
    const uint32_t flags = osThreadFlagsWait(
        UART_LIVE_DATA | UART_LIVE_STOP | UART_HOST_READY | UART_TX_ERROR, osFlagsWaitAny, ticks);
    if ((flags & osFlagsError) == 0U && (flags & UART_TX_ERROR) != 0U) {
        uartUploadStatus.error = UART_UPLOAD_ERROR_UART;
        uartUploadStatus.hal_error = m_hal_error;
        return -1;
    }
    return 0;
}

static void stream_live(void)
{
    uint32_t sequence = 0U, bytes = 0U, crc = UINT32_MAX;
    static int16_t packet[AUDIO_LIVE_PACKET_SAMPLES];
    uint32_t packet_samples = 0U;
    uint8_t *payload = m_tx_buffer + PP_UART_UPLOAD_HEADER_SIZE;
    uartUploadStatus.state = UART_UPLOAD_WAITING_HOST;
    pp_uart_put_u32(payload, PP_UART_START_FLAG_LIVE);
    if (upload_send_frame(PP_UART_UPLOAD_START, sequence++, 4U) != 0) goto failed;
    fill_config(AUDIO_RECORDING_SAMPLE_COUNT, PP_UART_UPLOAD_CAPTURE_LIVE, 0U);
    if (upload_send_frame(PP_UART_UPLOAD_CONFIG, sequence++, PP_UART_UPLOAD_CONFIG_SIZE) != 0)
        goto failed;

    uint32_t started = HAL_GetTick();
    while (!uartUploadStatus.host_ready && !m_live_stop_requested) {
        if (HAL_GetTick() - started >= UART_HOST_START_TIMEOUT_MS) goto host_timeout;
        if (live_wait(100U) != 0) goto failed;
    }
    if (!m_live_stop_requested && pdm_live_start() != PDM_RECORDING_OK) goto capture_error;
    uartUploadStatus.state = m_live_stop_requested ? UART_UPLOAD_STOPPING : UART_UPLOAD_SENDING;

    for (;;) {
        if (uartUploadStatus.host_ready && HAL_GetTick() - m_host_seen >= UART_HOST_TIMEOUT_MS)
            goto host_timeout;
        if (m_live_stop_requested) (void)pdm_live_stop();
        const pdm_live_status_t capture = pdm_live_get_status();
        const int pending = pdm_recording_get_status().pending_command != PDM_RECORDING_COMMAND_NONE;
        if (capture.state == PDM_RECORDING_ERROR || capture.state == PDM_RECORDING_OVERRUN)
            goto capture_error;
        const int running = pending || capture.state == PDM_RECORDING_ACTIVE;
        /* Read complete packets during capture; flush the short final packet
         * after Stop/limit. The single consumer owns the temporary PCM array. */
        packet_samples += pdm_live_read(packet + packet_samples,
                                        AUDIO_LIVE_PACKET_SAMPLES - packet_samples);
        if (packet_samples == AUDIO_LIVE_PACKET_SAMPLES || (!running && packet_samples)) {
            const uint32_t size = packet_samples * sizeof(int16_t);
            pp_uart_put_u32(payload, bytes);
            memcpy(payload + 4U, packet, size);
            crc = pp_uart_crc32_update(crc, payload + 4U, size);
            if (upload_send_frame(PP_UART_UPLOAD_DATA, sequence++, (uint16_t)(size + 4U)) != 0)
                goto failed;
            bytes += size;
            uartUploadStatus.sent_samples = bytes / sizeof(int16_t);
            packet_samples = 0U;
            continue;
        }
        if (!running && !packet_samples) break;
        if (live_wait(10U) != 0) goto failed;
    }
    pp_uart_put_u32(payload, bytes / sizeof(int16_t));
    pp_uart_put_u32(payload + 4U, bytes);
    pp_uart_put_u32(payload + 8U, crc ^ UINT32_MAX);
    if (upload_send_frame(PP_UART_UPLOAD_END, sequence++, 12U) != 0) goto failed;
    if (pdm_live_release() != PDM_RECORDING_OK) goto capture_error;
    const uint32_t mask = uart_lock();
    uartUploadStatus.state = UART_UPLOAD_COMPLETE;
    m_owner = UART_OWNER_NONE;
    __set_PRIMASK(mask);
    return;

host_timeout:
    uartUploadStatus.host_ready = 0U;
    uartUploadStatus.error = UART_UPLOAD_ERROR_HOST_TIMEOUT;
    goto failed;
capture_error:
    uartUploadStatus.error = UART_UPLOAD_ERROR_CAPTURE;
failed:
    /* Stop capture before releasing its reservation, including if Stop races
     * with the asynchronous Start command. Preserve stored SDRAM recordings. */
    started = HAL_GetTick();
    while (pdm_live_release() != PDM_RECORDING_OK) {
        (void)pdm_live_stop();
        if (HAL_GetTick() - started >= 1000U) {
            uartUploadStatus.error = UART_UPLOAD_ERROR_CAPTURE;
            break;
        }
        (void)live_wait(10U);
    }
    send_abort(sequence, bytes);
    const uint32_t error_mask = uart_lock();
    uartUploadStatus.state = UART_UPLOAD_ERROR;
    m_owner = UART_OWNER_NONE;
    __set_PRIMASK(error_mask);
}

static void upload_recording(void)
{
    uartUploadStatus.state = UART_UPLOAD_SENDING;
    uint32_t sequence = 0U;
    uint32_t audio_crc = UINT32_MAX;
    uint32_t offset = 0U;
    const uint32_t sample_count = m_upload_view.status.sample_count;
    const uint32_t byte_count = sample_count * sizeof(int16_t);
    uint8_t *payload = m_tx_buffer + PP_UART_UPLOAD_HEADER_SIZE;

    if (upload_send_frame(PP_UART_UPLOAD_START, sequence++, 0U) != 0) goto failed;

    fill_config(sample_count,
        m_upload_view.status.state == PDM_RECORDING_COMPLETE
            ? PP_UART_UPLOAD_CAPTURE_COMPLETE : PP_UART_UPLOAD_CAPTURE_STOPPED,
        m_upload_view.status.overrun_count);
    if (upload_send_frame(PP_UART_UPLOAD_CONFIG, sequence++,
                           PP_UART_UPLOAD_CONFIG_SIZE) != 0) goto failed;

    while (offset < byte_count) {
        const uint32_t remaining = byte_count - offset;
        const uint32_t size = remaining < PP_UART_UPLOAD_AUDIO_BYTES
            ? remaining : PP_UART_UPLOAD_AUDIO_BYTES;
        pp_uart_put_u32(payload, offset);
        memcpy(payload + 4U, (const uint8_t *)m_upload_view.samples + offset, size);
        audio_crc = pp_uart_crc32_update(audio_crc, payload + 4U, size);
        if (upload_send_frame(PP_UART_UPLOAD_DATA, sequence++, (uint16_t)(size + 4U)) != 0)
            goto failed;
        offset += size;
        uartUploadStatus.sent_samples = offset / sizeof(int16_t);
    }

    pp_uart_put_u32(payload, sample_count);
    pp_uart_put_u32(payload + 4U, byte_count);
    pp_uart_put_u32(payload + 8U, audio_crc ^ UINT32_MAX);
    if (upload_send_frame(PP_UART_UPLOAD_END, sequence++, 12U) != 0) goto failed;
    pdm_recording_release_buffer();
    const uint32_t mask = uart_lock();
    uartUploadStatus.state = UART_UPLOAD_COMPLETE;
    m_owner = UART_OWNER_NONE;
    __set_PRIMASK(mask);
    return;

failed:
    /* Best effort only: a broken UART/cable may prevent ABORT reaching the PC.
     * The receiver also rejects missing END messages and transfer timeouts. */
    send_abort(sequence, offset);
    pdm_recording_release_buffer();
    const uint32_t error_mask = uart_lock();
    uartUploadStatus.state = UART_UPLOAD_ERROR;
    m_owner = UART_OWNER_NONE;
    __set_PRIMASK(error_mask);
}

int exec_uart_task(UART_HandleTypeDef *const uart_hdl)
{
    if (uart_hdl == NULL) return -1;
    m_uart = uart_hdl;
    m_uart_thread = osThreadGetId();
    if (m_uart_thread == NULL) return -1;
    m_rx_position = 0U;
    m_rx_count = 0U;
    if (HAL_UARTEx_ReceiveToIdle_DMA(m_uart, m_rx_dma, sizeof(m_rx_dma)) != HAL_OK) return -1;
    (void)osThreadFlagsClear(UART_UPLOAD_REQUEST | UART_TX_DONE | UART_TX_ERROR |
                             UART_LIVE_DATA | UART_LIVE_STOP | UART_HOST_READY);
    __DMB();
    m_ready = 1U;

    for (;;) {
        const uint32_t flags = osThreadFlagsWait(
            UART_UPLOAD_REQUEST, osFlagsWaitAny, osWaitForever);
        if ((flags & osFlagsError) != 0U) {
            if (m_owner == UART_OWNER_UPLOAD &&
                (uartUploadStatus.state == UART_UPLOAD_QUEUED ||
                 uartUploadStatus.state == UART_UPLOAD_STOPPING)) {
                if (uartUploadStatus.live) (void)pdm_live_release();
                else pdm_recording_release_buffer();
                const uint32_t mask = uart_lock();
                uartUploadStatus.state = UART_UPLOAD_ERROR;
                uartUploadStatus.error = UART_UPLOAD_ERROR_RTOS;
                m_owner = UART_OWNER_NONE;
                __set_PRIMASK(mask);
            }
            osDelay(1U);
            continue;
        }
        if (m_owner == UART_OWNER_UPLOAD &&
            (uartUploadStatus.state == UART_UPLOAD_QUEUED ||
             uartUploadStatus.state == UART_UPLOAD_STOPPING)) {
            if (uartUploadStatus.live) stream_live();
            else upload_recording();
        }
    }
}

/* Existing diagnostic protocol is retained, serialized against audio uploads.
 * These APIs remain asynchronous: 0 sent/queued, 1 truncated, -1 busy/error. */
static int send_uart_integers(const void *buffer, size_t count,
                             const uint8_t marker[4], size_t integer_size)
{
    if (buffer == NULL || count == 0U || __get_IPSR() != 0U) return -1;
    const uint32_t mask = uart_lock();
    if (m_ready == 0U || m_owner != UART_OWNER_NONE) {
        __set_PRIMASK(mask);
        return -1;
    }
    m_owner = UART_OWNER_LEGACY;
    __set_PRIMASK(mask);

    size_t max_count = (UART_TX_MAX_SIZE - 6U) / integer_size;
    if (max_count > UINT8_MAX) max_count = UINT8_MAX;
    const int truncated = count > max_count;
    if (truncated) count = max_count;
    memcpy(m_tx_buffer, marker, 4U);
    m_tx_buffer[4] = (uint8_t)count;
    memcpy(m_tx_buffer + 5U, buffer, count * integer_size);
    uint8_t checksum = 0U;
    for (size_t i = 4U; i < 5U + count * integer_size; i++) checksum += m_tx_buffer[i];
    m_tx_buffer[5U + count * integer_size] = checksum;
    __DMB();
    if (HAL_UART_Transmit_DMA(m_uart, m_tx_buffer,
                              (uint16_t)(count * integer_size + 6U)) != HAL_OK) {
        const uint32_t release_mask = uart_lock();
        m_owner = UART_OWNER_NONE;
        __set_PRIMASK(release_mask);
        return -1;
    }
    return truncated;
}

int send_uart_int32(const int32_t *const buffer, size_t count)
{
    static const uint8_t marker[4] = {0xAA, 0x55, 0xA5, 0x5A};
    return send_uart_integers(buffer, count, marker, sizeof(*buffer));
}

int send_uart_int16(const int16_t *const buffer, size_t count)
{
    static const uint8_t marker[4] = {0xAA, 0x55, 0xA5, 0x5B};
    return send_uart_integers(buffer, count, marker, sizeof(*buffer));
}

