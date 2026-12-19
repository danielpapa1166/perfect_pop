#ifndef TEST_UART_H
#define TEST_UART_H
#include "stm32f7xx.h"
typedef struct { uint32_t ErrorCode; } UART_HandleTypeDef;
#define HAL_UART_ERROR_NONE 0U
uint32_t HAL_UART_GetError(UART_HandleTypeDef *uart);
uint32_t HAL_GetTick(void);
HAL_StatusTypeDef HAL_UART_Transmit_DMA(UART_HandleTypeDef *uart, uint8_t *data, uint16_t size);
HAL_StatusTypeDef HAL_UART_Transmit(UART_HandleTypeDef *uart, uint8_t *data,
                                   uint16_t size, uint32_t timeout);
HAL_StatusTypeDef HAL_UART_AbortTransmit(UART_HandleTypeDef *uart);
#endif
