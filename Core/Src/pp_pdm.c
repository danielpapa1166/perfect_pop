/*
 * pp_pdm.c
 *
 *  Created on: Aug 27, 2026
 *      Author: daniel_papa
 */


#include <string.h>
#include "pp_audio_buffer_config.h"

#include "cmsis_os2.h"

#include "main.h"
#include "pp_pdm.h"
#include "stm32f7xx_hal_def.h"



// ----------------------------------------------------------------------------

static DFSDM_Filter_HandleTypeDef * m_filter_handle = NULL;
static osThreadId_t m_capture_thread;
static volatile uint32_t m_dma_sequence;
static uint32_t m_handled_sequence;
static volatile uint8_t m_capture_ready;
static volatile uint8_t m_dma_running;
static uint32_t m_command_generation;
static volatile uint8_t m_live_reserved;
static uint8_t m_live_mode;
static int16_t m_live_queue[AUDIO_LIVE_QUEUE_SAMPLES];
static volatile uint32_t m_live_write, m_live_read;
static void (*m_live_notify)(void);
volatile pdm_live_status_t pdmLiveStatus;
#define PDM_CAPTURE_READY 1U
#define PDM_CONTROL_READY 2U
#define PDM_CLEAR_CHUNK_SAMPLES 2048U

_Static_assert(AUDIO_LEN > 0 && AUDIO_LEN % 2 == 0,
               "DMA capture requires two equal halves");
_Static_assert(AUDIO_RECORDING_SAMPLE_COUNT > 0,
               "Recording duration must be positive");
_Static_assert(AUDIO_LIVE_QUEUE_SAMPLES >= H_AUDIO_LEN,
               "Live queue must fit a DMA half");

/* NOLOAD: FMC is initialized before this task starts. No startup memset is
 * needed: sample_count identifies the portion written during this recording. */
int16_t pdmRecordingBuffer[AUDIO_RECORDING_SAMPLE_COUNT]
    __attribute__((section(".sdram_audio"), aligned(32)));
volatile pdm_recording_status_t pdmRecordingStatus;

// DTCM (default RAM) is not reachable by DMA2
int32_t micRecBuf[AUDIO_LEN] __attribute__((section(".dma_buffer")));
int16_t micAudioBuf[AUDIO_LEN] __attribute__((section(".dma_buffer")));

volatile uint8_t audioFilterHalfCplt = 0;
volatile uint8_t audioFilterCplt = 0;
volatile uint32_t audioFilterHalfCpltCount = 0;
volatile uint32_t audioFilterCpltCount = 0;
volatile uint32_t audioFilterErrorCode = 0;

/* A status snapshot / mailbox update takes only a few instructions. Preserve
 * the caller's IRQ mask; never call the RTOS or clear SDRAM under this lock. */
static uint32_t recording_lock(void)
{
    const uint32_t mask = __get_PRIMASK();
    __disable_irq();
    return mask;
}

pdm_recording_status_t pdm_recording_get_status(void)
{
    const uint32_t mask = recording_lock();
    const pdm_recording_status_t status = pdmRecordingStatus;
    __set_PRIMASK(mask);
    return status;
}

static pdm_recording_result_t recording_request(pdm_recording_command_t command)
{
    if (__get_IPSR() != 0U) {
        return PDM_RECORDING_INVALID_CONTEXT;
    }

    pdm_recording_result_t result = PDM_RECORDING_OK;
    int queued = 0;
    uint32_t generation = 0U;
    const uint32_t mask = recording_lock();
    const int live = command == PDM_RECORDING_COMMAND_START_LIVE ||
                     command == PDM_RECORDING_COMMAND_STOP_LIVE;
    if (m_capture_ready == 0U) {
        result = PDM_RECORDING_NOT_READY;
    }
    else if (m_live_reserved && !live) result = PDM_RECORDING_BUSY;
    else if (live && !m_live_reserved) result = PDM_RECORDING_INVALID_STATE;
    else if (pdmRecordingStatus.pending_command != PDM_RECORDING_COMMAND_NONE) {
        result = PDM_RECORDING_BUSY;
    }
    else if (pdmRecordingStatus.buffer_in_use != 0U &&
             command != PDM_RECORDING_COMMAND_STOP) {
        result = PDM_RECORDING_BUSY;
    }
    else if ((command == PDM_RECORDING_COMMAND_START ||
              command == PDM_RECORDING_COMMAND_START_LIVE) && m_dma_running != 0U) {
        result = PDM_RECORDING_BUSY;
    }
    else if (command == PDM_RECORDING_COMMAND_CLEAR && m_dma_running != 0U) {
        result = PDM_RECORDING_INVALID_STATE;
    }
    else if ((command != PDM_RECORDING_COMMAND_STOP &&
              command != PDM_RECORDING_COMMAND_STOP_LIVE) || m_dma_running != 0U) {
        pdmRecordingStatus.pending_command = command;
        generation = ++m_command_generation;
        queued = 1;
    }
    __set_PRIMASK(mask);

    if (queued != 0 &&
        (osThreadFlagsSet(m_capture_thread, PDM_CONTROL_READY) & osFlagsError) != 0U) {
        const uint32_t retry_mask = recording_lock();
        if (m_command_generation == generation &&
            pdmRecordingStatus.pending_command == command) {
            pdmRecordingStatus.pending_command = PDM_RECORDING_COMMAND_NONE;
        }
        __set_PRIMASK(retry_mask);
        return PDM_RECORDING_COMMAND_ERROR;
    }
    return result;
}

pdm_recording_result_t pdm_recording_start(void)
{
    return recording_request(PDM_RECORDING_COMMAND_START);
}

pdm_recording_result_t pdm_recording_stop(void)
{
    return recording_request(PDM_RECORDING_COMMAND_STOP);
}

pdm_recording_result_t pdm_recording_clear(void)
{
    return recording_request(PDM_RECORDING_COMMAND_CLEAR);
}

pdm_recording_result_t pdm_recording_acquire_buffer(pdm_recording_view_t *view)
{
    if (__get_IPSR() != 0U) return PDM_RECORDING_INVALID_CONTEXT;
    if (view == NULL) return PDM_RECORDING_INVALID_ARGUMENT;

    pdm_recording_result_t result = PDM_RECORDING_OK;
    const uint32_t mask = recording_lock();
    if (m_capture_ready == 0U) result = PDM_RECORDING_NOT_READY;
    else if (m_live_reserved || m_dma_running != 0U || pdmRecordingStatus.buffer_in_use != 0U ||
             pdmRecordingStatus.pending_command != PDM_RECORDING_COMMAND_NONE) {
        result = PDM_RECORDING_BUSY;
    }
    else if (pdmRecordingStatus.sample_count == 0U ||
             (pdmRecordingStatus.state != PDM_RECORDING_COMPLETE &&
              pdmRecordingStatus.state != PDM_RECORDING_STOPPED)) {
        result = PDM_RECORDING_INVALID_STATE;
    }
    else {
        pdmRecordingStatus.buffer_in_use = 1U;
        view->samples = pdmRecordingBuffer;
        view->status = pdmRecordingStatus;
    }
    __set_PRIMASK(mask);
    return result;
}

void pdm_recording_release_buffer(void)
{
    const uint32_t mask = recording_lock();
    pdmRecordingStatus.buffer_in_use = 0U;
    __set_PRIMASK(mask);
}

pdm_live_status_t pdm_live_get_status(void)
{
    const uint32_t mask = recording_lock();
    const pdm_live_status_t status = pdmLiveStatus;
    __set_PRIMASK(mask);
    return status;
}

pdm_recording_result_t pdm_live_reserve(void (*notify)(void))
{
    if (__get_IPSR() != 0U) return PDM_RECORDING_INVALID_CONTEXT;
    pdm_recording_result_t result = PDM_RECORDING_OK;
    const uint32_t mask = recording_lock();
    if (!m_capture_ready) result = PDM_RECORDING_NOT_READY;
    else if (m_live_reserved || m_dma_running || pdmRecordingStatus.buffer_in_use ||
             pdmRecordingStatus.pending_command != PDM_RECORDING_COMMAND_NONE)
        result = PDM_RECORDING_BUSY;
    else {
        m_live_reserved = 1U;
        m_live_mode = 1U;
        m_live_write = m_live_read = 0U;
        m_live_notify = notify;
        pdmLiveStatus = (pdm_live_status_t){ .state = PDM_RECORDING_WAITING_HOST };
    }
    __set_PRIMASK(mask);
    return result;
}

pdm_recording_result_t pdm_live_start(void)
{
    return recording_request(PDM_RECORDING_COMMAND_START_LIVE);
}

pdm_recording_result_t pdm_live_stop(void)
{
    return recording_request(PDM_RECORDING_COMMAND_STOP_LIVE);
}

pdm_recording_result_t pdm_live_release(void)
{
    if (__get_IPSR() != 0U) return PDM_RECORDING_INVALID_CONTEXT;
    const uint32_t mask = recording_lock();
    if (m_dma_running || pdmRecordingStatus.pending_command != PDM_RECORDING_COMMAND_NONE) {
        __set_PRIMASK(mask);
        return PDM_RECORDING_BUSY;
    }
    if (pdmLiveStatus.state == PDM_RECORDING_WAITING_HOST)
        pdmLiveStatus.state = PDM_RECORDING_STOPPED;
    m_live_reserved = m_live_mode = 0U;
    m_live_notify = NULL;
    __set_PRIMASK(mask);
    return PDM_RECORDING_OK;
}

uint32_t pdm_live_read(int16_t *samples, uint32_t capacity)
{
    if (!samples || !capacity || !m_live_reserved) return 0U;
    const uint32_t read = m_live_read;
    const uint32_t available = m_live_write - read;
    const uint32_t count = available < capacity ? available : capacity;
    const uint32_t offset = read % AUDIO_LIVE_QUEUE_SAMPLES;
    uint32_t first = AUDIO_LIVE_QUEUE_SAMPLES - offset;
    if (first > count) first = count;
    __DMB();
    memcpy(samples, &m_live_queue[offset], first * sizeof(int16_t));
    memcpy(samples + first, m_live_queue, (count - first) * sizeof(int16_t));
    __DMB();
    m_live_read = read + count;
    return count;
}

static void capture_set_state(pdm_recording_state_t state)
{
    if (m_live_mode) pdmLiveStatus.state = state;
    else pdmRecordingStatus.state = state;
}

// ----------------------------------------------------------------------------

void HAL_DFSDM_FilterRegConvHalfCpltCallback(
		DFSDM_Filter_HandleTypeDef *hdfsdm_filter) {

	if (hdfsdm_filter == m_filter_handle) {
		audioFilterHalfCpltCount++;
		audioFilterHalfCplt = 1;
		m_dma_sequence++;
		(void)osThreadFlagsSet(m_capture_thread, PDM_CAPTURE_READY);
	}
}
void HAL_DFSDM_FilterRegConvCpltCallback(
		DFSDM_Filter_HandleTypeDef *hdfsdm_filter) {

	if (hdfsdm_filter == m_filter_handle) {
		audioFilterCpltCount++;
		audioFilterCplt = 1;
		m_dma_sequence++;
		(void)osThreadFlagsSet(m_capture_thread, PDM_CAPTURE_READY);
	}
}

void HAL_DFSDM_FilterErrorCallback(
		DFSDM_Filter_HandleTypeDef *hdfsdm_filter) {
	if (hdfsdm_filter == m_filter_handle) {
		audioFilterErrorCode = hdfsdm_filter->ErrorCode;
		(void)osThreadFlagsSet(m_capture_thread, PDM_CAPTURE_READY);
	}
}

// ----------------------------------------------------------------------------




/* NDTR also catches a DMA boundary reached before its IRQ has been serviced.
 * Sequence checking catches missed/coalesced wakeups. Both must be checked
 * before and after copying a half, as DMA keeps running during the copy. */
static int recording_half_is_stable(uint32_t sequence, size_t offset)
{
    const uint32_t remaining = __HAL_DMA_GET_COUNTER(m_filter_handle->hdmaReg);
    const int inactive = (offset == 0U)
        ? (remaining > 0U && remaining <= H_AUDIO_LEN)
        : (remaining > H_AUDIO_LEN && remaining <= AUDIO_LEN);
    return inactive && m_dma_sequence == sequence;
}

static pdm_recording_state_t recording_overrun(void)
{
    if (m_live_mode) pdmLiveStatus.overrun_count++;
    else pdmRecordingStatus.overrun_count++;
    return PDM_RECORDING_OVERRUN;
}

static pdm_recording_state_t recording_filter_error(void)
{
    return (audioFilterErrorCode == DFSDM_FILTER_ERROR_REGULAR_OVERRUN)
        ? recording_overrun() : PDM_RECORDING_ERROR;
}

static pdm_recording_state_t recording_copy_half(uint32_t sequence)
{
    const size_t offset = (sequence & 1U) != 0U ? 0U : H_AUDIO_LEN;
    if (!recording_half_is_stable(sequence, offset)) {
        return recording_overrun();
    }

    __DMB();
    for (size_t i = offset; i < offset + H_AUDIO_LEN; i++) {
        micAudioBuf[i] = (int16_t)(micRecBuf[i] >> 8);
    }
    __DMB();
    if (!recording_half_is_stable(sequence, offset)) {
        return recording_overrun();
    }
    if (audioFilterErrorCode != DFSDM_FILTER_ERROR_NONE) {
        return recording_filter_error();
    }

    const uint32_t stored = m_live_mode ? pdmLiveStatus.sample_count : pdmRecordingStatus.sample_count;
    const uint32_t remaining = AUDIO_RECORDING_SAMPLE_COUNT - stored;
    const uint32_t count = remaining < H_AUDIO_LEN ? remaining : H_AUDIO_LEN;
    if (m_live_mode) {
        const uint32_t write = m_live_write;
        if (count > AUDIO_LIVE_QUEUE_SAMPLES - (write - m_live_read)) return recording_overrun();
        const uint32_t position = write % AUDIO_LIVE_QUEUE_SAMPLES;
        uint32_t first = AUDIO_LIVE_QUEUE_SAMPLES - position;
        if (first > count) first = count;
        memcpy(&m_live_queue[position], &micAudioBuf[offset], first * sizeof(int16_t));
        memcpy(m_live_queue, &micAudioBuf[offset + first], (count - first) * sizeof(int16_t));
        __DMB();
        m_live_write = write + count;
        pdmLiveStatus.sample_count = stored + count;
        if (m_live_notify && m_live_write - m_live_read >= AUDIO_LIVE_PACKET_SAMPLES)
            m_live_notify();
    }
    else {
        memcpy(&pdmRecordingBuffer[stored], &micAudioBuf[offset], count * sizeof(int16_t));
        __DMB();
        pdmRecordingStatus.sample_count = stored + count;
    }
    return (stored + count == AUDIO_RECORDING_SAMPLE_COUNT)
        ? PDM_RECORDING_COMPLETE : PDM_RECORDING_ACTIVE;
}

static void recording_start_dma(void)
{
    (void)osThreadFlagsClear(PDM_CAPTURE_READY);
	m_dma_sequence = 0U;
    m_handled_sequence = 0U;
	audioFilterHalfCplt = 0U;
	audioFilterCplt = 0U;
	audioFilterHalfCpltCount = 0U;
	audioFilterCpltCount = 0U;
	audioFilterErrorCode = DFSDM_FILTER_ERROR_NONE;
    m_filter_handle->ErrorCode = DFSDM_FILTER_ERROR_NONE;
    if (m_live_mode) {
        pdmLiveStatus.sample_count = pdmLiveStatus.overrun_count = 0U;
    }
    else {
        pdmRecordingStatus.sample_count = pdmRecordingStatus.overrun_count = 0U;
    }
    capture_set_state(PDM_RECORDING_ACTIVE);

	memset(micRecBuf, 0, sizeof(micRecBuf));
	memset(micAudioBuf, 0, sizeof(micAudioBuf));
	/* DMA mode does not enable regular-overrun interrupts in this HAL. */
	m_filter_handle->Instance->FLTICR = DFSDM_FLTICR_CLRROVRF;
	SET_BIT(m_filter_handle->Instance->FLTCR2, DFSDM_FLTCR2_ROVRIE);
	const HAL_StatusTypeDef res = HAL_DFSDM_FilterRegularStart_DMA(
			m_filter_handle, micRecBuf, AUDIO_LEN);

	if (res != HAL_OK) {
		CLEAR_BIT(m_filter_handle->Instance->FLTCR2, DFSDM_FLTCR2_ROVRIE);
        capture_set_state(PDM_RECORDING_ERROR);
        if (m_live_mode && m_live_notify) m_live_notify();
	}
    else {
        m_dma_running = 1U;
    }
}

static void recording_stop_dma(pdm_recording_state_t result)
{
    CLEAR_BIT(m_filter_handle->Instance->FLTCR2, DFSDM_FLTCR2_ROVRIE);
    if (HAL_DFSDM_FilterRegularStop_DMA(m_filter_handle) != HAL_OK) {
        result = PDM_RECORDING_ERROR;
    }
    else {
        m_dma_running = 0U;
    }
    if ((result == PDM_RECORDING_COMPLETE || result == PDM_RECORDING_STOPPED) &&
        audioFilterErrorCode != DFSDM_FILTER_ERROR_NONE) {
        result = recording_filter_error();
    }
    __DSB();
    capture_set_state(result);
    (void)osThreadFlagsClear(PDM_CAPTURE_READY);
    if (m_live_mode && m_live_notify) m_live_notify();
}

static void recording_clear_buffer(void)
{
    pdmRecordingStatus.state = PDM_RECORDING_CLEARING;
    pdmRecordingStatus.sample_count = 0U;
    for (uint32_t offset = 0U; offset < AUDIO_RECORDING_SAMPLE_COUNT;) {
        const uint32_t remaining = AUDIO_RECORDING_SAMPLE_COUNT - offset;
        const uint32_t count = remaining < PDM_CLEAR_CHUNK_SAMPLES
            ? remaining : PDM_CLEAR_CHUNK_SAMPLES;
        memset(&pdmRecordingBuffer[offset], 0, count * sizeof(pdmRecordingBuffer[0]));
        offset += count;
        /* Bound SDRAM traffic and yield to the display while clearing. */
        osDelay(1U);
    }
    __DSB();
    pdmRecordingStatus.overrun_count = 0U;
    audioFilterErrorCode = DFSDM_FILTER_ERROR_NONE;
    pdmRecordingStatus.state = PDM_RECORDING_IDLE;
}

int exec_pdm_task(DFSDM_Filter_HandleTypeDef * const dfsdm_filter_hdl)
{
    if (dfsdm_filter_hdl == NULL || dfsdm_filter_hdl->hdmaReg == NULL) {
        pdmRecordingStatus.state = PDM_RECORDING_ERROR;
        return -1;
    }
    m_filter_handle = dfsdm_filter_hdl;
    m_capture_thread = osThreadGetId();
    if (m_capture_thread == NULL) {
        pdmRecordingStatus.state = PDM_RECORDING_ERROR;
        return -1;
    }
    (void)osThreadFlagsClear(PDM_CAPTURE_READY | PDM_CONTROL_READY);
    pdmRecordingStatus.state = PDM_RECORDING_IDLE;
    pdmRecordingStatus.sample_count = 0U;
    pdmRecordingStatus.overrun_count = 0U;
    pdmRecordingStatus.pending_command = PDM_RECORDING_COMMAND_NONE;
    pdmRecordingStatus.buffer_in_use = 0U;
    m_live_reserved = m_live_mode = 0U;
    pdmLiveStatus = (pdm_live_status_t){0};
    __DMB();
    m_capture_ready = 1U;

    for (;;) {
        const uint32_t flags = osThreadFlagsWait(
            PDM_CAPTURE_READY | PDM_CONTROL_READY, osFlagsWaitAny, osWaitForever);
        if ((flags & osFlagsError) != 0U) {
            if (m_dma_running != 0U) {
                recording_stop_dma(PDM_RECORDING_ERROR);
            }
            else {
                capture_set_state(PDM_RECORDING_ERROR);
            }
            const uint32_t mask = recording_lock();
            pdmRecordingStatus.pending_command = PDM_RECORDING_COMMAND_NONE;
            __set_PRIMASK(mask);
            osDelay(1U);
            continue;
        }

        const pdm_recording_command_t command = pdm_recording_get_status().pending_command;
        if (command != PDM_RECORDING_COMMAND_NONE) {
            switch (command) {
                case PDM_RECORDING_COMMAND_START:
                    m_live_mode = 0U;
                    recording_start_dma();
                    break;
                case PDM_RECORDING_COMMAND_START_LIVE:
                    m_live_mode = 1U;
                    recording_start_dma();
                    break;
                case PDM_RECORDING_COMMAND_STOP:
                case PDM_RECORDING_COMMAND_STOP_LIVE:
                    /* The limit/error may have stopped DMA after the caller
                     * queued Stop. Preserve that terminal state in this case. */
                    if (m_dma_running != 0U) {
                        recording_stop_dma(PDM_RECORDING_STOPPED);
                    }
                    break;
                case PDM_RECORDING_COMMAND_CLEAR:
                    recording_clear_buffer();
                    break;
                default:
                    break;
            }
            const uint32_t mask = recording_lock();
            pdmRecordingStatus.pending_command = PDM_RECORDING_COMMAND_NONE;
            __set_PRIMASK(mask);
            continue; /* Ignore stale DMA flags from before this command. */
        }

        /* A failed DMA stop leaves the hardware running, but the retained
         * recording must stay frozen until Stop can succeed or the board resets. */
        if (m_dma_running == 0U ||
            (m_live_mode ? pdmLiveStatus.state : pdmRecordingStatus.state) != PDM_RECORDING_ACTIVE ||
            (flags & PDM_CAPTURE_READY) == 0U) {
            continue;
        }
        pdm_recording_state_t result;
        const uint32_t sequence = m_dma_sequence;
        if (audioFilterErrorCode != DFSDM_FILTER_ERROR_NONE) {
            result = recording_filter_error();
        }
        else if (sequence - m_handled_sequence != 1U) {
            result = recording_overrun();
        }
        else {
            result = recording_copy_half(sequence);
            m_handled_sequence = sequence;
            audioFilterHalfCplt = 0U;
            audioFilterCplt = 0U;
        }
        if (result != PDM_RECORDING_ACTIVE) {
            recording_stop_dma(result);
        }
    }
}
