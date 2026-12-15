#ifndef TEST_CMSIS_OS2_H
#define TEST_CMSIS_OS2_H

#include <stdint.h>

typedef void *osThreadId_t;
#define osFlagsWaitAny 0U
#define osWaitForever UINT32_MAX
#define osFlagsError 0x80000000U

osThreadId_t osThreadGetId(void);
uint32_t osKernelGetTickFreq(void);
uint32_t osThreadFlagsSet(osThreadId_t thread, uint32_t flags);
uint32_t osThreadFlagsClear(uint32_t flags);
uint32_t osThreadFlagsWait(uint32_t flags, uint32_t options, uint32_t timeout);
int osDelay(uint32_t ticks);

#endif
