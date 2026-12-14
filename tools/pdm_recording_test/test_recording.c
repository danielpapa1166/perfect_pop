/* Exercise the actual capture task with simulated DMA callbacks and RTOS waits.
 * Hardware timing and physical SDRAM still require validation on the board. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>

#include "../../Core/Src/pp_pdm.c"

typedef enum {
    NORMAL, BACKLOG, OVERWRITE_DURING_COPY, OVERWRITE_BEFORE_IRQ,
    HARDWARE_OVERRUN, DMA_ERROR, WAIT_ERROR, START_ERROR, STOP_ERROR
} test_mode_t;

static test_mode_t mode;
static jmp_buf task_finished;
static DFSDM_Filter_TypeDef registers;
static DMA_HandleTypeDef dma;
static DFSDM_Filter_HandleTypeDef filter = { &registers, &dma, 0U };
static uint32_t pending_flags, emitted_halves, barrier_count, stop_count;

static int16_t expected_sample(uint32_t index)
{
    return (int16_t)((int32_t)(index % 65536U) - 32768);
}

static void emit_half(void)
{
    const uint32_t offset = emitted_halves % 2U == 0U ? 0U : H_AUDIO_LEN;
    for (uint32_t i = 0U; i < H_AUDIO_LEN; i++) {
        micRecBuf[offset + i] =
            (int32_t)expected_sample(emitted_halves * H_AUDIO_LEN + i) * 256;
    }
    emitted_halves++;
    dma.remaining = offset == 0U ? H_AUDIO_LEN : AUDIO_LEN;
    if (offset == 0U) {
        HAL_DFSDM_FilterRegConvHalfCpltCallback(&filter);
    }
    else {
        HAL_DFSDM_FilterRegConvCpltCallback(&filter);
    }
}

osThreadId_t osThreadGetId(void) { return &filter; }

uint32_t osThreadFlagsSet(osThreadId_t thread, uint32_t flags)
{
    assert(thread == &filter);
    pending_flags |= flags;
    return pending_flags;
}

uint32_t osThreadFlagsClear(uint32_t flags)
{
    const uint32_t previous = pending_flags;
    pending_flags &= ~flags;
    return previous;
}

uint32_t osThreadFlagsWait(uint32_t flags, uint32_t options, uint32_t timeout)
{
    assert(flags == PDM_CAPTURE_READY && options == osFlagsWaitAny);
    assert(timeout == osWaitForever);
    if (mode == WAIT_ERROR) return osFlagsError;

    if ((mode == HARDWARE_OVERRUN || mode == DMA_ERROR) && emitted_halves == 2U) {
        filter.ErrorCode = mode == HARDWARE_OVERRUN
            ? DFSDM_FILTER_ERROR_REGULAR_OVERRUN : DFSDM_FILTER_ERROR_DMA;
        HAL_DFSDM_FilterErrorCallback(&filter);
    }
    else {
        emit_half();
        if (mode == BACKLOG) emit_half();
        if (mode == OVERWRITE_BEFORE_IRQ) dma.remaining = AUDIO_LEN;
    }
    return osThreadFlagsClear(flags);
}

void test_memory_barrier(void)
{
    barrier_count++;
    if (mode == OVERWRITE_DURING_COPY && barrier_count == 2U) emit_half();
}

HAL_StatusTypeDef HAL_DFSDM_FilterRegularStart_DMA(
    DFSDM_Filter_HandleTypeDef *handle, int32_t *buffer, uint32_t length)
{
    assert(handle == &filter && buffer == micRecBuf && length == AUDIO_LEN);
    assert((registers.FLTCR2 & DFSDM_FLTCR2_ROVRIE) != 0U);
    return mode == START_ERROR ? HAL_ERROR : HAL_OK;
}

HAL_StatusTypeDef HAL_DFSDM_FilterRegularStop_DMA(DFSDM_Filter_HandleTypeDef *handle)
{
    assert(handle == &filter);
    stop_count++;
    return mode == STOP_ERROR ? HAL_ERROR : HAL_OK;
}

int osDelay(uint32_t ticks)
{
    assert(ticks == 1000U);
    assert(pdmRecordingStatus.state != PDM_RECORDING_ACTIVE);
    assert(stop_count == 1U);
    longjmp(task_finished, 1);
}

static void run(test_mode_t selected)
{
    mode = selected;
    pending_flags = emitted_halves = barrier_count = stop_count = 0U;
    filter.ErrorCode = DFSDM_FILTER_ERROR_NONE;
    registers.FLTCR2 = 0U;
    if (setjmp(task_finished) == 0) {
        assert(exec_pdm_task(&filter) == -1);
        assert(mode == START_ERROR);
        assert(stop_count == 0U);
    }
    assert((registers.FLTCR2 & DFSDM_FLTCR2_ROVRIE) == 0U);
    assert(pdmRecordingStatus.sample_count <= AUDIO_RECORDING_SAMPLE_COUNT);
    for (uint32_t i = 0U; i < pdmRecordingStatus.sample_count; i++) {
        assert(pdmRecordingBuffer[i] == expected_sample(i));
    }
}

int main(void)
{
    assert(sizeof(pdmRecordingBuffer) == 2880000U);
    run(NORMAL);
    assert(pdmRecordingStatus.state == PDM_RECORDING_COMPLETE);
    assert(pdmRecordingStatus.sample_count == 1440000U);
    assert(pdmRecordingStatus.overrun_count == 0U);

    for (test_mode_t selected = BACKLOG; selected <= OVERWRITE_BEFORE_IRQ; selected++) {
        run(selected);
        assert(pdmRecordingStatus.state == PDM_RECORDING_OVERRUN);
        assert(pdmRecordingStatus.sample_count == 0U);
        assert(pdmRecordingStatus.overrun_count == 1U);
    }
    run(HARDWARE_OVERRUN);
    assert(pdmRecordingStatus.state == PDM_RECORDING_OVERRUN);
    assert(pdmRecordingStatus.sample_count == AUDIO_LEN);
    assert(pdmRecordingStatus.overrun_count == 1U);

    run(DMA_ERROR);
    assert(pdmRecordingStatus.state == PDM_RECORDING_ERROR);
    assert(pdmRecordingStatus.sample_count == AUDIO_LEN);
    assert(pdmRecordingStatus.overrun_count == 0U);

    run(WAIT_ERROR);
    assert(pdmRecordingStatus.state == PDM_RECORDING_ERROR);
    assert(pdmRecordingStatus.sample_count == 0U);
    run(START_ERROR);
    assert(pdmRecordingStatus.state == PDM_RECORDING_ERROR);
    run(STOP_ERROR);
    assert(pdmRecordingStatus.state == PDM_RECORDING_ERROR);

    assert(exec_pdm_task(NULL) == -1);
    assert(pdmRecordingStatus.state == PDM_RECORDING_ERROR);
    puts("PASS: full 30-second capture, ordering, DMA overwrite, overruns and failures");
    return 0;
}
