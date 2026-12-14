#ifndef TEST_DFSDM_H
#define TEST_DFSDM_H

#include <stdint.h>

typedef enum { HAL_OK, HAL_ERROR } HAL_StatusTypeDef;
typedef struct { uint32_t remaining; } DMA_HandleTypeDef;
typedef struct { uint32_t FLTICR, FLTCR2; } DFSDM_Filter_TypeDef;
typedef struct {
    DFSDM_Filter_TypeDef *Instance;
    DMA_HandleTypeDef *hdmaReg;
    uint32_t ErrorCode;
} DFSDM_Filter_HandleTypeDef;

#define DFSDM_FILTER_ERROR_NONE 0U
#define DFSDM_FILTER_ERROR_REGULAR_OVERRUN 1U
#define DFSDM_FILTER_ERROR_DMA 3U
#define DFSDM_FLTICR_CLRROVRF 1U
#define DFSDM_FLTCR2_ROVRIE 1U
#define __HAL_DMA_GET_COUNTER(dma) ((dma)->remaining)
#define SET_BIT(reg, bits) ((reg) |= (bits))
#define CLEAR_BIT(reg, bits) ((reg) &= ~(bits))

void test_memory_barrier(void);
uint32_t test_get_primask(void);
void test_disable_irq(void);
void test_set_primask(uint32_t mask);
uint32_t test_get_ipsr(void);
#define __get_PRIMASK() test_get_primask()
#define __disable_irq() test_disable_irq()
#define __set_PRIMASK(mask) test_set_primask(mask)
#define __get_IPSR() test_get_ipsr()
#define __DMB() test_memory_barrier()
#define __DSB() ((void)0)

HAL_StatusTypeDef HAL_DFSDM_FilterRegularStart_DMA(
    DFSDM_Filter_HandleTypeDef *filter, int32_t *buffer, uint32_t length);
HAL_StatusTypeDef HAL_DFSDM_FilterRegularStop_DMA(
    DFSDM_Filter_HandleTypeDef *filter);

#endif
