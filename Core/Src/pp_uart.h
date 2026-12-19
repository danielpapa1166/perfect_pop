/*
 * pp_uart.h
 *
 *  Created on: Aug 27, 2026
 *      Author: daniel_papa
 */

#ifndef SRC_PP_UART_H_
#define SRC_PP_UART_H_

#include <stddef.h>
#include <stdint.h>

#include "stm32f7xx.h"
#include "stm32f7xx_hal_uart.h"
#include "stm32f7xx_hal_uart_ex.h"

typedef enum {
    UART_UPLOAD_IDLE = 0,
    UART_UPLOAD_QUEUED,
    UART_UPLOAD_SENDING,
    UART_UPLOAD_COMPLETE,
    UART_UPLOAD_ERROR,
    UART_UPLOAD_WAITING_HOST,
    UART_UPLOAD_STOPPING
} uart_upload_state_t;

typedef enum {
    UART_UPLOAD_OK = 0,
    UART_UPLOAD_NOT_READY,
    UART_UPLOAD_BUSY,
    UART_UPLOAD_NO_RECORDING,
    UART_UPLOAD_INVALID_CONTEXT,
    UART_UPLOAD_REQUEST_ERROR
} uart_upload_result_t;

typedef enum {
    UART_UPLOAD_ERROR_NONE = 0,
    UART_UPLOAD_ERROR_TX_START,
    UART_UPLOAD_ERROR_TX_TIMEOUT,
    UART_UPLOAD_ERROR_UART,
    UART_UPLOAD_ERROR_TX_ABORT,
    UART_UPLOAD_ERROR_RTOS,
    UART_UPLOAD_ERROR_HOST_TIMEOUT,
    UART_UPLOAD_ERROR_CAPTURE
} uart_upload_error_t;

typedef struct {
    uart_upload_state_t state;
    uint32_t transfer_id;
    uint32_t total_samples;
    uint32_t sent_samples;
    uart_upload_error_t error;
    uint32_t hal_error;
    uint8_t live;
    uint8_t host_ready;
} uart_upload_status_t;

extern volatile uart_upload_status_t uartUploadStatus;

/* Task-context request, e.g. an LVGL button callback. OK means queued.
 * Only nonempty COMPLETE/STOPPED recordings may be uploaded. Capture Start
 * and Clear are rejected until the UART task releases the recording buffer.
 * COMPLETE means the UART finished sending, not that the passive PC saved it.
 * Upload never deletes samples: the same recording can be uploaded again. */
uart_upload_result_t uart_upload_recording(void);
uart_upload_status_t uart_upload_get_status(void);

/* Live START/CONFIG -> host READY -> capture. Stop drains the queue and sends
 * END; the configured recording limit also stops live capture automatically. */
uart_upload_result_t uart_live_start(void);
uart_upload_result_t uart_live_stop(void);

int exec_uart_task(UART_HandleTypeDef * const uart_hdl);
int send_uart_int32(const int32_t * const txBuffer, size_t bufferSize);
int send_uart_int16(const int16_t * const txBuffer, size_t bufferSize);


#endif /* SRC_PP_UART_H_ */
