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
    PDM_RECORDING_ERROR,
    PDM_RECORDING_STOPPED,
    PDM_RECORDING_CLEARING,
    PDM_RECORDING_WAITING_HOST
} pdm_recording_state_t;

typedef enum {
    PDM_RECORDING_COMMAND_NONE = 0,
    PDM_RECORDING_COMMAND_START,
    PDM_RECORDING_COMMAND_STOP,
    PDM_RECORDING_COMMAND_CLEAR,
    PDM_RECORDING_COMMAND_START_LIVE,
    PDM_RECORDING_COMMAND_STOP_LIVE
} pdm_recording_command_t;

typedef enum {
    PDM_RECORDING_OK = 0,
    PDM_RECORDING_NOT_READY,
    PDM_RECORDING_BUSY,
    PDM_RECORDING_INVALID_STATE,
    PDM_RECORDING_INVALID_CONTEXT,
    PDM_RECORDING_COMMAND_ERROR,
    PDM_RECORDING_INVALID_ARGUMENT
} pdm_recording_result_t;

typedef struct {
    pdm_recording_state_t state;
    uint32_t sample_count;
    uint32_t overrun_count;
    pdm_recording_command_t pending_command;
    uint8_t buffer_in_use;
} pdm_recording_status_t;

typedef struct {
    const int16_t *samples;
    pdm_recording_status_t status;
} pdm_recording_view_t;

typedef struct {
    pdm_recording_state_t state;
    uint32_t sample_count;
    uint32_t overrun_count;
} pdm_live_status_t;
extern volatile pdm_live_status_t pdmLiveStatus;

/* Inspect these in GDB. Only samples below sample_count are valid.
 * COMPLETE means the entire recording is retained and DMA has stopped. */
extern int16_t pdmRecordingBuffer[AUDIO_RECORDING_SAMPLE_COUNT];
extern volatile pdm_recording_status_t pdmRecordingStatus;

/* Task-context commands (including LVGL event callbacks), not GPIO/DMA ISRs.
 * OK means accepted; pending_command becomes NONE after execution. Commands
 * do not wait for DMA or SDRAM work. Only one command may be pending at a time.
 * Completion/failure is reported by get_status(). NOT_READY means the capture
 * task has not initialized yet. BUSY requests can be retried later. */

/* Start a NEW recording at sample zero, discarding the previous valid prefix.
 * Resets sample/overrun counters; unused SDRAM contents are not zeroed. */
pdm_recording_result_t pdm_recording_start(void);

/* Stop and retain samples already stored. Does not append a partially filled
 * DMA half. Stopping an inactive capture is an OK no-op. */
pdm_recording_result_t pdm_recording_stop(void);

/* Physically zero the entire recording buffer and reset status to IDLE.
 * Rejected while DMA is active. Status is CLEARING during the operation. */
pdm_recording_result_t pdm_recording_clear(void);

/* Coherent status snapshot; use this instead of reading individual globals
 * from another task. Reading status is also safe in interrupt context. */
pdm_recording_status_t pdm_recording_get_status(void);

/* Task-context read lease for an upload: accepts nonempty COMPLETE/STOPPED
 * recordings only. Start/Clear remain BUSY until the owner releases the view.
 * The owner must release exactly once, including on transfer failure. */
pdm_recording_result_t pdm_recording_acquire_buffer(pdm_recording_view_t *view);
void pdm_recording_release_buffer(void);

/* UART worker owns a live reservation from handshake through END/ABORT.
 * Stored SDRAM audio and its recording status are preserved. Start/Clear and
 * buffered uploads are blocked until release. All calls are task-context.
 * notify is called by the capture task when a packet is ready or DMA stops. */
pdm_recording_result_t pdm_live_reserve(void (*notify)(void));
pdm_recording_result_t pdm_live_start(void);
pdm_recording_result_t pdm_live_stop(void);
pdm_recording_result_t pdm_live_release(void);
pdm_live_status_t pdm_live_get_status(void);
/* Single consumer (UART task). Returns the number of samples copied. */
uint32_t pdm_live_read(int16_t *samples, uint32_t capacity);

/* Long-running capture worker. Initializes the module, then waits for Start. */
int exec_pdm_task(DFSDM_Filter_HandleTypeDef * const dfsdm_filter_hdl);



#endif /* SRC_PP_PDM_H_ */
