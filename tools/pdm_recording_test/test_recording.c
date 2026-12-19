/* Test the actual capture task/API with simulated DMA and RTOS waits. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include "../../Core/Src/pp_pdm.c"

typedef enum {
    NORMAL, BACKLOG, OVERWRITE_DURING_COPY, OVERWRITE_BEFORE_IRQ,
    HARDWARE_OVERRUN, DMA_ERROR, WAIT_ERROR, START_ERROR, STOP_ERROR,
    MANUAL_STOP, RESTART_AND_CLEAR, NOTIFY_ERROR, STOP_AT_LIMIT,
    LIVE_AUTO, LIVE_MANUAL, LIVE_QUEUE_FULL, LIVE_DMA_ERROR, LIVE_START_ERROR, LIVE_STOP_ERROR
} test_mode_t;

static test_mode_t mode;
static jmp_buf task_finished;
static DFSDM_Filter_TypeDef registers;
static DMA_HandleTypeDef dma;
static DFSDM_Filter_HandleTypeDef filter = { &registers, &dma, 0U };
static uint32_t pending_flags, emitted_halves, stop_count, start_count;
static uint32_t irq_mask, ipsr, copy_barriers, control_phase, clear_delays;
static int initial_start_issued, overwrite_armed, fail_notification;
static int stop_error_checked;
static uint32_t live_consumed, live_notifications;

static int16_t expected_sample(uint32_t index)
{
    return (int16_t)((int32_t)(index % 65536U) - 32768);
}

uint32_t test_get_primask(void) { return irq_mask; }
void test_disable_irq(void) { irq_mask = 1U; }
void test_set_primask(uint32_t mask) { irq_mask = mask; }
uint32_t test_get_ipsr(void) { return ipsr; }

static void check_status_api(void)
{
    irq_mask = 1U;
    (void)pdm_recording_get_status();
    assert(irq_mask == 1U);
    irq_mask = 0U;
    ipsr = 1U;
    assert(pdm_recording_start() == PDM_RECORDING_INVALID_CONTEXT);
    assert(pdm_recording_stop() == PDM_RECORDING_INVALID_CONTEXT);
    assert(pdm_recording_clear() == PDM_RECORDING_INVALID_CONTEXT);
    pdm_recording_view_t view;
    assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_INVALID_CONTEXT);
    (void)pdm_recording_get_status();
    assert(irq_mask == 0U);
    ipsr = 0U;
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
    if (offset == 0U) HAL_DFSDM_FilterRegConvHalfCpltCallback(&filter);
    else HAL_DFSDM_FilterRegConvCpltCallback(&filter);
}

osThreadId_t osThreadGetId(void) { return &filter; }

uint32_t osThreadFlagsSet(osThreadId_t thread, uint32_t flags)
{
    assert(thread == &filter);
    assert(irq_mask == 0U);
    if (fail_notification) {
        fail_notification = 0;
        return osFlagsError;
    }
    pending_flags |= flags;
    return pending_flags;
}

uint32_t osThreadFlagsClear(uint32_t flags)
{
    const uint32_t previous = pending_flags;
    pending_flags &= ~flags;
    return previous;
}

static void finish(void)
{
    assert(pdm_recording_get_status().pending_command == PDM_RECORDING_COMMAND_NONE);
    longjmp(task_finished, 1);
}

static void live_notify(void) { live_notifications++; }

static void consume_live(void)
{
    int16_t samples[137];
    uint32_t count;
    while ((count = pdm_live_read(samples, 137U)) != 0U) {
        for (uint32_t i = 0U; i < count; i++)
            assert(samples[i] == expected_sample(live_consumed++));
    }
}

static uint32_t live_step(uint32_t flags)
{
    if (!initial_start_issued) {
        pdmRecordingStatus.state = PDM_RECORDING_STOPPED;
        pdmRecordingStatus.sample_count = 8U;
        ipsr = 1U;
        assert(pdm_live_reserve(live_notify) == PDM_RECORDING_INVALID_CONTEXT);
        ipsr = 0U;
        assert(pdm_live_reserve(live_notify) == PDM_RECORDING_OK);
        assert(pdm_live_get_status().state == PDM_RECORDING_WAITING_HOST);
        assert(start_count == 0U);
        assert(pdm_recording_start() == PDM_RECORDING_BUSY);
        assert(pdm_recording_clear() == PDM_RECORDING_BUSY);
        pdm_recording_view_t view;
        assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_BUSY);
        assert(pdm_live_start() == PDM_RECORDING_OK);
        initial_start_issued = 1;
    }
    else {
        const pdm_live_status_t status = pdm_live_get_status();
        if (mode != LIVE_QUEUE_FULL || status.state != PDM_RECORDING_ACTIVE) consume_live();
        if (status.state != PDM_RECORDING_ACTIVE) {
            if (mode == LIVE_STOP_ERROR) {
                assert(m_dma_running && status.state == PDM_RECORDING_ERROR);
                assert(pdm_live_release() == PDM_RECORDING_BUSY);
                /* Retry Stop after the simulated peripheral failure clears. */
                stop_error_checked = 1;
                assert(pdm_live_stop() == PDM_RECORDING_OK);
                return osThreadFlagsClear(flags);
            }
            assert(!m_dma_running && live_consumed == status.sample_count);
            assert(live_notifications > 0U);
            assert(pdm_live_release() == PDM_RECORDING_OK);
            assert(pdmRecordingStatus.state == PDM_RECORDING_STOPPED);
            assert(pdmRecordingStatus.sample_count == 8U);
            pdm_recording_view_t view;
            assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_OK);
            pdm_recording_release_buffer();
            finish();
        }
        assert(pdm_live_release() == PDM_RECORDING_BUSY);
        if ((mode == LIVE_MANUAL || mode == LIVE_STOP_ERROR) && emitted_halves == 17U) {
            assert(pdm_live_stop() == PDM_RECORDING_OK);
        }
        else if (mode == LIVE_DMA_ERROR && emitted_halves == 2U) {
            filter.ErrorCode = DFSDM_FILTER_ERROR_DMA;
            HAL_DFSDM_FilterErrorCallback(&filter);
        }
        else emit_half();
    }
    return osThreadFlagsClear(flags);
}

uint32_t osThreadFlagsWait(uint32_t flags, uint32_t options, uint32_t timeout)
{
    assert(flags == (PDM_CAPTURE_READY | PDM_CONTROL_READY));
    assert(options == osFlagsWaitAny && timeout == osWaitForever);
    assert(irq_mask == 0U);
    if (pending_flags != 0U) return osThreadFlagsClear(flags);
    if (mode >= LIVE_AUTO) {
        if (mode == LIVE_STOP_ERROR && stop_error_checked) {
            assert(!m_dma_running && pdm_live_release() == PDM_RECORDING_OK);
            finish();
        }
        return live_step(flags);
    }

    const pdm_recording_status_t status = pdm_recording_get_status();
    if (!initial_start_issued) {
        /* Startup must remain idle until a client requests Start. */
        assert(status.state == PDM_RECORDING_IDLE && start_count == 0U);
        assert(pdm_recording_stop() == PDM_RECORDING_OK);
        check_status_api();
        if (mode == NOTIFY_ERROR) {
            fail_notification = 1;
            assert(pdm_recording_start() == PDM_RECORDING_COMMAND_ERROR);
            assert(pdm_recording_get_status().pending_command == PDM_RECORDING_COMMAND_NONE);
        }
        assert(pdm_recording_start() == PDM_RECORDING_OK);
        assert(pdm_recording_start() == PDM_RECORDING_BUSY);
        assert(pdm_recording_stop() == PDM_RECORDING_BUSY);
        assert(pdm_recording_clear() == PDM_RECORDING_BUSY);
        initial_start_issued = 1;
    }
    else if (status.state != PDM_RECORDING_ACTIVE) {
        if (mode == STOP_ERROR) {
            assert(status.state == PDM_RECORDING_ERROR && m_dma_running != 0U);
            assert(pdm_recording_start() == PDM_RECORDING_BUSY);
            assert(pdm_recording_clear() == PDM_RECORDING_INVALID_STATE);
            if (!stop_error_checked) {
                stop_error_checked = 1;
                emit_half();
                return osThreadFlagsClear(flags);
            }
            assert(stop_count == 1U); /* No more recording work after the error. */
            finish();
        }
        assert(m_dma_running == 0U);
        if (mode == RESTART_AND_CLEAR && control_phase == 0U) {
            assert(status.state == PDM_RECORDING_STOPPED);
            assert(status.sample_count == AUDIO_LEN);
            assert(pdmRecordingBuffer[AUDIO_LEN] == (int16_t)0xA5A5);
            assert(pdm_recording_stop() == PDM_RECORDING_OK);
            assert(pdm_recording_clear() == PDM_RECORDING_OK);
            control_phase++;
        }
        else if (mode == RESTART_AND_CLEAR && control_phase == 1U) {
            assert(status.state == PDM_RECORDING_IDLE && status.sample_count == 0U);
            assert(status.overrun_count == 0U && clear_delays > 0U);
            for (uint32_t i = 0U; i < AUDIO_RECORDING_SAMPLE_COUNT; i++) {
                assert(pdmRecordingBuffer[i] == 0);
            }
            assert(pdm_recording_start() == PDM_RECORDING_OK);
            control_phase++;
        }
        else finish();
    }
    else {
        assert(pdm_recording_start() == PDM_RECORDING_BUSY);
        assert(pdm_recording_clear() == PDM_RECORDING_INVALID_STATE);
        if (mode == WAIT_ERROR) return osFlagsError;

        if ((mode == MANUAL_STOP || mode == RESTART_AND_CLEAR) && emitted_halves == 2U) {
            /* Stop takes priority when a completed DMA event arrives with it. */
            emit_half();
            assert(pdm_recording_stop() == PDM_RECORDING_OK);
        }
        else if ((mode == HARDWARE_OVERRUN || mode == DMA_ERROR) && emitted_halves == 2U) {
            filter.ErrorCode = mode == HARDWARE_OVERRUN
                ? DFSDM_FILTER_ERROR_REGULAR_OVERRUN : DFSDM_FILTER_ERROR_DMA;
            HAL_DFSDM_FilterErrorCallback(&filter);
        }
        else {
            emit_half();
            if (mode == BACKLOG) emit_half();
            if (mode == OVERWRITE_BEFORE_IRQ) dma.remaining = AUDIO_LEN;
            if (mode == OVERWRITE_DURING_COPY) {
                overwrite_armed = 1;
                copy_barriers = 0U;
            }
        }
    }
    assert(pending_flags != 0U);
    return osThreadFlagsClear(flags);
}

void test_memory_barrier(void)
{
    /* A client may request Stop while the final half is being committed. */
    if (mode == STOP_AT_LIMIT &&
        pdmRecordingStatus.state == PDM_RECORDING_ACTIVE &&
        pdmRecordingStatus.sample_count == AUDIO_RECORDING_SAMPLE_COUNT - H_AUDIO_LEN &&
        pdmRecordingStatus.pending_command == PDM_RECORDING_COMMAND_NONE) {
        assert(pdm_recording_stop() == PDM_RECORDING_OK);
    }
    if (overwrite_armed && ++copy_barriers == 2U) {
        overwrite_armed = 0;
        emit_half();
    }
}

HAL_StatusTypeDef HAL_DFSDM_FilterRegularStart_DMA(
    DFSDM_Filter_HandleTypeDef *handle, int32_t *buffer, uint32_t length)
{
    assert(handle == &filter && buffer == micRecBuf && length == AUDIO_LEN);
    assert((registers.FLTCR2 & DFSDM_FLTCR2_ROVRIE) != 0U);
    start_count++;
    emitted_halves = 0U;
    return mode == START_ERROR || mode == LIVE_START_ERROR ? HAL_ERROR : HAL_OK;
}

HAL_StatusTypeDef HAL_DFSDM_FilterRegularStop_DMA(DFSDM_Filter_HandleTypeDef *handle)
{
    assert(handle == &filter);
    stop_count++;
    return mode == STOP_ERROR || (mode == LIVE_STOP_ERROR && !stop_error_checked) ? HAL_ERROR : HAL_OK;
}

int osDelay(uint32_t ticks)
{
    assert(ticks == 1U && irq_mask == 0U);
    const pdm_recording_status_t status = pdm_recording_get_status();
    if (mode == WAIT_ERROR && status.state == PDM_RECORDING_ERROR) finish();
    assert(status.state == PDM_RECORDING_CLEARING && m_dma_running == 0U);
    assert(status.pending_command == PDM_RECORDING_COMMAND_CLEAR);
    assert(pdm_recording_start() == PDM_RECORDING_BUSY);
    assert(pdm_recording_stop() == PDM_RECORDING_BUSY);
    assert(pdm_recording_clear() == PDM_RECORDING_BUSY);
    clear_delays++;
    return 0;
}

static void run(test_mode_t selected)
{
    mode = selected;
    pending_flags = emitted_halves = stop_count = start_count = 0U;
    irq_mask = ipsr = copy_barriers = control_phase = clear_delays = 0U;
    initial_start_issued = overwrite_armed = fail_notification = 0;
    stop_error_checked = 0;
    live_consumed = live_notifications = 0U;
    m_capture_ready = m_dma_running = 0U;
    m_capture_thread = NULL;
    filter.ErrorCode = DFSDM_FILTER_ERROR_NONE;
    registers.FLTCR2 = 0U;
    memset(pdmRecordingBuffer, 0xA5, sizeof(pdmRecordingBuffer));
    assert(pdm_recording_start() == PDM_RECORDING_NOT_READY);
    assert(pdm_recording_stop() == PDM_RECORDING_NOT_READY);
    assert(pdm_recording_clear() == PDM_RECORDING_NOT_READY);
    if (setjmp(task_finished) == 0) {
        (void)exec_pdm_task(&filter);
        assert(!"capture worker unexpectedly returned");
    }
    assert((registers.FLTCR2 & DFSDM_FLTCR2_ROVRIE) == 0U);
    const pdm_recording_status_t status = pdm_recording_get_status();
    if (mode >= LIVE_AUTO) {
        for (uint32_t i = 0U; i < AUDIO_RECORDING_SAMPLE_COUNT; i++)
            assert(pdmRecordingBuffer[i] == (int16_t)0xA5A5);
        return;
    }
    assert(status.sample_count <= AUDIO_RECORDING_SAMPLE_COUNT);
    for (uint32_t i = 0U; i < status.sample_count; i++) {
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
    pdm_recording_view_t view;
    assert(pdm_recording_acquire_buffer(NULL) == PDM_RECORDING_INVALID_ARGUMENT);
    assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_OK);
    assert(view.samples == pdmRecordingBuffer && view.status.sample_count == 1440000U);
    assert(pdm_recording_get_status().buffer_in_use == 1U);
    assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_BUSY);
    assert(pdm_recording_start() == PDM_RECORDING_BUSY);
    assert(pdm_recording_clear() == PDM_RECORDING_BUSY);
    assert(pdm_recording_stop() == PDM_RECORDING_OK);
    pdm_recording_release_buffer();
    assert(pdm_recording_get_status().buffer_in_use == 0U);
    for (test_mode_t selected = BACKLOG; selected <= OVERWRITE_BEFORE_IRQ; selected++) {
        run(selected);
        assert(pdmRecordingStatus.state == PDM_RECORDING_OVERRUN);
        assert(pdmRecordingStatus.sample_count == 0U);
        assert(pdmRecordingStatus.overrun_count == 1U);
        assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_INVALID_STATE);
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
    run(MANUAL_STOP);
    assert(pdmRecordingStatus.state == PDM_RECORDING_STOPPED);
    assert(pdmRecordingStatus.sample_count == AUDIO_LEN);
    assert(pdm_recording_acquire_buffer(&view) == PDM_RECORDING_OK);
    pdm_recording_release_buffer();
    run(RESTART_AND_CLEAR);
    assert(pdmRecordingStatus.state == PDM_RECORDING_STOPPED);
    assert(pdmRecordingStatus.sample_count == AUDIO_LEN);
    assert(start_count == 2U && stop_count == 2U);
    run(NOTIFY_ERROR);
    assert(pdmRecordingStatus.state == PDM_RECORDING_COMPLETE);
    run(STOP_AT_LIMIT);
    assert(pdmRecordingStatus.state == PDM_RECORDING_COMPLETE);
    assert(pdmRecordingStatus.sample_count == AUDIO_RECORDING_SAMPLE_COUNT);
    assert(stop_count == 1U);

    run(LIVE_AUTO);
    assert(pdmLiveStatus.state == PDM_RECORDING_COMPLETE);
    assert(live_consumed == AUDIO_RECORDING_SAMPLE_COUNT && pdmLiveStatus.overrun_count == 0U);
    run(LIVE_MANUAL);
    assert(pdmLiveStatus.state == PDM_RECORDING_STOPPED && live_consumed == 1020U);
    run(LIVE_QUEUE_FULL);
    assert(pdmLiveStatus.state == PDM_RECORDING_OVERRUN && pdmLiveStatus.overrun_count == 1U);
    assert(live_consumed == 8160U);
    run(LIVE_DMA_ERROR);
    assert(pdmLiveStatus.state == PDM_RECORDING_ERROR && live_consumed == 120U);
    run(LIVE_START_ERROR);
    assert(pdmLiveStatus.state == PDM_RECORDING_ERROR && live_consumed == 0U);
    run(LIVE_STOP_ERROR);
    assert(pdmLiveStatus.state == PDM_RECORDING_STOPPED && stop_count == 2U);

    m_capture_ready = 0U;
    assert(exec_pdm_task(NULL) == -1);
    assert(pdmRecordingStatus.state == PDM_RECORDING_ERROR);
    puts("PASS: buffered/live capture, queue wrap/overrun, stop/limit, retained SDRAM and failures");
    return 0;
}
