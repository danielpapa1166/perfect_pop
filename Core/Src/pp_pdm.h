/*
 * pp_pdm.h
 *
 *  Created on: Aug 27, 2026
 *      Author: daniel_papa
 */

#ifndef SRC_PP_PDM_H_
#define SRC_PP_PDM_H_

#include "stm32f7xx_hal_dfsdm.h"
#include "pp_audio_buffer_config.h"

typedef enum {
    PDM_RECORDING_IDLE = 0,
    PDM_RECORDING_ACTIVE,
    PDM_RECORDING_COMPLETE,
    PDM_RECORDING_OVERRUN,
    PDM_RECORDING_ERROR
} pdm_recording_state_t;

typedef struct {
    pdm_recording_state_t state;
    uint32_t sample_count;
    uint32_t overrun_count;
} pdm_recording_status_t;

/* Inspect these in GDB. Only samples below sample_count are valid.
 * COMPLETE means the entire recording is retained and DMA has stopped. */
extern int16_t pdmRecordingBuffer[AUDIO_RECORDING_SAMPLE_COUNT];
extern volatile pdm_recording_status_t pdmRecordingStatus;

int exec_pdm_task(DFSDM_Filter_HandleTypeDef * const dfsdm_filter_hdl);



#endif /* SRC_PP_PDM_H_ */
