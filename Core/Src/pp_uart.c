/*
 * UART diagnostic frames and device-initiated buffered audio upload.
 * The UART task owns uploads; the PC sends no commands or acknowledgements.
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

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "Upload PCM is little endian");

typedef enum { UART_OWNER_NONE, UART_OWNER_LEGACY, UART_OWNER_UPLOAD } uart_owner_t;

static UART_HandleTypeDef *m_uart;
static osThreadId_t m_uart_thread;
static volatile uint8_t m_ready;
static volatile uart_owner_t m_owner;
static volatile uint32_t m_hal_error;
static uint32_t m_next_transfer_id;
static pdm_recording_view_t m_upload_view;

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

uart_upload_result_t uart_upload_recording(void)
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

    const pdm_recording_result_t acquired = pdm_recording_acquire_buffer(&m_upload_view);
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
        .total_samples = m_upload_view.status.sample_count,
    };
    __set_PRIMASK(status_mask);
    __DMB();
    if ((osThreadFlagsSet(m_uart_thread, UART_UPLOAD_REQUEST) & osFlagsError) != 0U) {
        pdm_recording_release_buffer();
        const uint32_t release_mask = uart_lock();
        uartUploadStatus.state = UART_UPLOAD_ERROR;
        uartUploadStatus.error = UART_UPLOAD_ERROR_RTOS;
        m_owner = UART_OWNER_NONE;
        __set_PRIMASK(release_mask);
        return UART_UPLOAD_REQUEST_ERROR;
    }
    return UART_UPLOAD_OK;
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

    pp_uart_put_u32(payload, AUDIO_SAMPLE_RATE_HZ);
    pp_uart_put_u16(payload + 4U, 16U);
    pp_uart_put_u16(payload + 6U, 1U);
    pp_uart_put_u32(payload + 8U, sample_count);
    pp_uart_put_u32(payload + 12U, byte_count);
    pp_uart_put_u32(payload + 16U, PP_UART_UPLOAD_PCM_S16LE);
    pp_uart_put_u32(payload + 20U,
        m_upload_view.status.state == PDM_RECORDING_COMPLETE
            ? PP_UART_UPLOAD_CAPTURE_COMPLETE : PP_UART_UPLOAD_CAPTURE_STOPPED);
    pp_uart_put_u32(payload + 24U, m_upload_view.status.overrun_count);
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
    if (m_ready != 0U) {
        pp_uart_put_u32(payload, uartUploadStatus.error);
        pp_uart_put_u32(payload + 4U, offset);
        const size_t size = pp_uart_upload_frame(m_tx_buffer, PP_UART_UPLOAD_ABORT,
            uartUploadStatus.transfer_id, sequence, 8U);
        (void)HAL_UART_Transmit(m_uart, m_tx_buffer, (uint16_t)size, 100U);
    }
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
    (void)osThreadFlagsClear(UART_UPLOAD_REQUEST | UART_TX_DONE | UART_TX_ERROR);
    __DMB();
    m_ready = 1U;

    for (;;) {
        const uint32_t flags = osThreadFlagsWait(
            UART_UPLOAD_REQUEST, osFlagsWaitAny, osWaitForever);
        if ((flags & osFlagsError) != 0U) {
            if (m_owner == UART_OWNER_UPLOAD && uartUploadStatus.state == UART_UPLOAD_QUEUED) {
                pdm_recording_release_buffer();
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
            uartUploadStatus.state == UART_UPLOAD_QUEUED) upload_recording();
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

