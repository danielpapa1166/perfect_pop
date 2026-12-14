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
#define PDM_CAPTURE_READY 1U

_Static_assert(AUDIO_LEN > 0 && AUDIO_LEN % 2 == 0,
               "DMA capture requires two equal halves");
_Static_assert(AUDIO_RECORDING_SAMPLE_COUNT > 0,
               "Recording duration must be positive");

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
    pdmRecordingStatus.overrun_count++;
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

    const uint32_t stored = pdmRecordingStatus.sample_count;
    const uint32_t remaining = AUDIO_RECORDING_SAMPLE_COUNT - stored;
    const uint32_t count = remaining < H_AUDIO_LEN ? remaining : H_AUDIO_LEN;
    memcpy(&pdmRecordingBuffer[stored], &micAudioBuf[offset],
           count * sizeof(pdmRecordingBuffer[0]));
    __DMB();
    pdmRecordingStatus.sample_count = stored + count;
    return (pdmRecordingStatus.sample_count == AUDIO_RECORDING_SAMPLE_COUNT)
        ? PDM_RECORDING_COMPLETE : PDM_RECORDING_ACTIVE;
}

int exec_pdm_task(DFSDM_Filter_HandleTypeDef * const dfsdm_filter_hdl) {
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
	(void)osThreadFlagsClear(PDM_CAPTURE_READY);
	m_dma_sequence = 0U;
	audioFilterHalfCplt = 0U;
	audioFilterCplt = 0U;
	audioFilterHalfCpltCount = 0U;
	audioFilterCpltCount = 0U;
	audioFilterErrorCode = DFSDM_FILTER_ERROR_NONE;
	pdmRecordingStatus.sample_count = 0U;
	pdmRecordingStatus.overrun_count = 0U;
	pdmRecordingStatus.state = PDM_RECORDING_ACTIVE;

	memset(micRecBuf, 0, sizeof(micRecBuf));
	memset(micAudioBuf, 0, sizeof(micAudioBuf));
	/* DMA mode does not enable regular-overrun interrupts in this HAL. */
	m_filter_handle->Instance->FLTICR = DFSDM_FLTICR_CLRROVRF;
	SET_BIT(m_filter_handle->Instance->FLTCR2, DFSDM_FLTCR2_ROVRIE);
	const HAL_StatusTypeDef res = HAL_DFSDM_FilterRegularStart_DMA(
			m_filter_handle, micRecBuf, AUDIO_LEN);

	if (res != HAL_OK) {
		CLEAR_BIT(m_filter_handle->Instance->FLTCR2, DFSDM_FLTCR2_ROVRIE);
		pdmRecordingStatus.state = PDM_RECORDING_ERROR;
		return -1;
	}

    uint32_t handled_sequence = 0U;
    pdm_recording_state_t result = PDM_RECORDING_ACTIVE;
    while (result == PDM_RECORDING_ACTIVE) {
        const uint32_t flags = osThreadFlagsWait(
            PDM_CAPTURE_READY, osFlagsWaitAny, osWaitForever);
        if ((flags & osFlagsError) != 0U) {
            result = PDM_RECORDING_ERROR;
            break;
        }
        if (audioFilterErrorCode != DFSDM_FILTER_ERROR_NONE) {
            result = recording_filter_error();
            break;
        }

        const uint32_t sequence = m_dma_sequence;
        if (sequence - handled_sequence != 1U) {
            result = recording_overrun();
            break;
        }
        result = recording_copy_half(sequence);
        handled_sequence = sequence;
        audioFilterHalfCplt = 0U;
        audioFilterCplt = 0U;
    }

    /* Stop on full buffer or the first overrun/error. Retain the valid prefix
     * instead of presenting a recording with silently missing samples. */
    CLEAR_BIT(m_filter_handle->Instance->FLTCR2, DFSDM_FLTCR2_ROVRIE);
    if (HAL_DFSDM_FilterRegularStop_DMA(m_filter_handle) != HAL_OK) {
        result = PDM_RECORDING_ERROR;
    }
    if (result == PDM_RECORDING_COMPLETE &&
        audioFilterErrorCode != DFSDM_FILTER_ERROR_NONE) {
        result = recording_filter_error();
    }
    __DSB();
    pdmRecordingStatus.state = result;

    /* Startup-only test: keep the recording available for debugger inspection.
     * A later start/stop command interface can replace this idle loop. */
    for (;;) {
        osDelay(1000U);
    }
}
