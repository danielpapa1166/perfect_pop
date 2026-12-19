/*
 * pp_display_control.c
 *
 *  Created on: Oct 15, 2026
 *      Author: daniel_papa
 */

#include "pp_display_control.h"
#include "pp_screen_painter.h"
#include "main.h"
#include "otm8009a.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "stm32f7xx_hal.h"
#include "lvgl.h"
#include "ft6x06.h"
#include "pp_pdm.h"
#include "pp_uart.h"

#define LCD_W    800U
#define LCD_H    480U
#define DISPLAY_REFRESH_TIMEOUT_MS 100U
#define TOUCH_I2C_ADDRESS 0x54U /* Same shifted address as main.c. */
#define TOUCH_I2C_TIMEOUT_MS 20U


#define SDRAM_BASE_ADDR 0xC0000000UL
static volatile uint32_t * const sdram_ptr = (volatile uint32_t *)SDRAM_BASE_ADDR;

lv_obj_t *label = NULL;

static LTDC_HandleTypeDef * m_ltdc_ptr;
static DSI_HandleTypeDef * m_dsi_ptr;

extern I2C_HandleTypeDef hi2c4;

static lv_indev_t *s_touch_indev;
static lv_point_t s_touch_point;
static lv_indev_state_t s_touch_state = LV_INDEV_STATE_RELEASED;
static volatile uint32_t s_touch_irq_count;
static uint32_t s_touch_irq_handled;
static lv_obj_t *s_capture_button;
static lv_obj_t *s_capture_button_label;
static lv_obj_t *s_clear_button;
static lv_obj_t *s_upload_button;
static lv_obj_t *s_live_streaming_checkbox;
static lv_obj_t *s_capture_status_label;
static pdm_recording_result_t s_capture_command_result;
static uart_upload_result_t s_upload_request_result;
static int s_last_action_upload;
static int s_live_streaming_selected;

void display_touch_interrupt_handler(void)
{
    /* ISR context: defer all I2C and LVGL work to the display task. */
    s_touch_irq_count++;
}

static void touch_read_callback(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = s_touch_point;
    data->state = s_touch_state;
}

static void touch_init(void)
{
    s_touch_indev = lv_indev_create();
    if (s_touch_indev == NULL) {
        Error_Handler();
        return;
    }
    lv_indev_set_type(s_touch_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_touch_indev, touch_read_callback);
    lv_indev_set_mode(s_touch_indev, LV_INDEV_MODE_EVENT);

    /* main.c initializes the FT6X06 in polling mode; enable its INT output. */
    uint8_t mode = FT6X06_G_MODE_INTERRUPT_TRIGGER;
    if (HAL_I2C_Mem_Write(&hi2c4, TOUCH_I2C_ADDRESS, FT6X06_GMODE_REG,
                          I2C_MEMADD_SIZE_8BIT, &mode, sizeof(mode),
                          TOUCH_I2C_TIMEOUT_MS) != HAL_OK) {
        Error_Handler();
        return;
    }

    /* GPIO/EXTI/NVIC configuration belongs to CubeMX's MX_GPIO_Init().
     * Request a startup sample without counting it as a hardware interrupt.
     * The ISR may already have run before the display task was initialized. */
    s_touch_irq_handled = s_touch_irq_count - 1U;
}

static void touch_process(void)
{
    const uint32_t irq_count = s_touch_irq_count;
    if (irq_count == s_touch_irq_handled &&
        s_touch_state == LV_INDEV_STATE_RELEASED &&
        HAL_GPIO_ReadPin(LCD_INT_GPIO_Port, LCD_INT_Pin) == GPIO_PIN_SET) {
        return;
    }

    /* Read status and the first point together. main.c's touch reads run in
     * this same task, so they cannot overlap this transaction. */
    uint8_t report[5];
    if (HAL_I2C_Mem_Read(&hi2c4, TOUCH_I2C_ADDRESS, FT6X06_TD_STAT_REG,
                         I2C_MEMADD_SIZE_8BIT, report, sizeof(report),
                         TOUCH_I2C_TIMEOUT_MS) != HAL_OK) {
        return; /* Keep the previous state and retry, avoiding a false press. */
    }

    const uint32_t touches = report[0] & FT6X06_TD_STATUS_BIT_MASK;
    if (touches > FT6X06_MAX_NB_TOUCH) {
        return;
    }
    if (touches != 0U) {
        const uint32_t raw_x =
            ((uint32_t)(report[1] & FT6X06_P1_XH_TP_BIT_MASK) << 8) | report[2];
        const uint32_t raw_y =
            ((uint32_t)(report[3] & FT6X06_P1_YH_TP_BIT_MASK) << 8) | report[4];
        if (raw_x >= LCD_H || raw_y >= LCD_W) {
            return;
        }

        /* STM32F769I Discovery landscape: swap axes, then invert screen Y. */
        s_touch_point.x = (int32_t)raw_y;
        s_touch_point.y = (int32_t)(LCD_H - 1U - raw_x);
        s_touch_state = LV_INDEV_STATE_PRESSED;
    }
    else {
        s_touch_state = LV_INDEV_STATE_RELEASED;
    }

    /* An IRQ arriving during I2C remains pending for the next task iteration.
     * While pressed, keep sampling to detect release even without another IRQ.
     * The caller's existing 100 ms period also limits short-tap detection. */
    s_touch_irq_handled = irq_count;
    lv_indev_read(s_touch_indev);
}

static const char *recording_state_text(pdm_recording_status_t status)
{
    switch (status.pending_command) {
        case PDM_RECORDING_COMMAND_START: return "Starting";
        case PDM_RECORDING_COMMAND_STOP: return "Stopping";
        case PDM_RECORDING_COMMAND_CLEAR: return "Clearing";
        default: break;
    }
    switch (status.state) {
        case PDM_RECORDING_IDLE: return "Idle";
        case PDM_RECORDING_ACTIVE: return "Recording";
        case PDM_RECORDING_COMPLETE: return "Complete";
        case PDM_RECORDING_STOPPED: return "Stopped";
        case PDM_RECORDING_CLEARING: return "Clearing";
        case PDM_RECORDING_OVERRUN: return "Capture overrun";
        default: return "Capture error";
    }
}

static const char *recording_command_message(void)
{
    if (s_last_action_upload) {
        switch (s_upload_request_result) {
            case UART_UPLOAD_OK: return "";
            case UART_UPLOAD_NOT_READY: return "UART is not ready";
            case UART_UPLOAD_BUSY: return "UART or recording buffer is busy";
            case UART_UPLOAD_NO_RECORDING: return "No stopped recording to upload";
            case UART_UPLOAD_INVALID_CONTEXT: return "Upload requires task context";
            default: return "Upload request failed";
        }
    }
    switch (s_capture_command_result) {
        case PDM_RECORDING_OK: return "";
        case PDM_RECORDING_NOT_READY: return "Capture is not ready";
        case PDM_RECORDING_BUSY: return "Capture is busy";
        case PDM_RECORDING_INVALID_STATE: return "Stop capture before clearing";
        case PDM_RECORDING_INVALID_CONTEXT: return "Command requires task context";
        default: return "Capture command failed";
    }
}

static const char *upload_state_text(uart_upload_state_t state)
{
    switch (state) {
        case UART_UPLOAD_IDLE: return "Idle";
        case UART_UPLOAD_QUEUED: return "Queued";
        case UART_UPLOAD_SENDING: return "Sending";
        case UART_UPLOAD_COMPLETE: return "Sent";
        case UART_UPLOAD_WAITING_HOST: return "Waiting for PC";
        case UART_UPLOAD_STOPPING: return "Stopping";
        default: return "Failed";
    }
}

static int transfer_busy(uart_upload_status_t status)
{
    return status.state == UART_UPLOAD_QUEUED || status.state == UART_UPLOAD_SENDING ||
           status.state == UART_UPLOAD_WAITING_HOST || status.state == UART_UPLOAD_STOPPING;
}

static const char *stream_error_text(uart_upload_status_t status)
{
    if (!status.live || status.state != UART_UPLOAD_ERROR) return recording_command_message();
    switch (status.error) {
        case UART_UPLOAD_ERROR_HOST_TIMEOUT: return "PC not ready or disconnected";
        case UART_UPLOAD_ERROR_CAPTURE: return "Capture failed / queue overrun";
        default: return "UART transfer failed";
    }
}

static void recording_controls_update(void)
{
    const pdm_recording_status_t status = pdm_recording_get_status();
    const uart_upload_status_t upload = uart_upload_get_status();
    const int pending = status.pending_command != PDM_RECORDING_COMMAND_NONE;
    const int active = status.state == PDM_RECORDING_ACTIVE;
    const int upload_busy = transfer_busy(upload);
    const int live_busy = upload_busy && upload.live;
    const int backend_busy = pending || active || status.buffer_in_use || upload_busy;
    const int capture_button_disabled = s_live_streaming_selected
        ? ((!live_busy && backend_busy) || upload.state == UART_UPLOAD_STOPPING)
        : (pending || status.buffer_in_use || upload_busy);

    lv_label_set_text(s_capture_button_label, s_live_streaming_selected
        ? (live_busy ? "Stop stream" : "Start stream")
        : (active ? "Stop recording" : "Start recording"));
    if (capture_button_disabled) lv_obj_add_state(s_capture_button, LV_STATE_DISABLED);
    else lv_obj_remove_state(s_capture_button, LV_STATE_DISABLED);
    if (s_live_streaming_selected || backend_busy) lv_obj_add_state(s_clear_button, LV_STATE_DISABLED);
    else lv_obj_remove_state(s_clear_button, LV_STATE_DISABLED);
    const int uploadable = status.sample_count > 0U &&
        (status.state == PDM_RECORDING_COMPLETE || status.state == PDM_RECORDING_STOPPED);
    if (s_live_streaming_selected || backend_busy || !uploadable)
        lv_obj_add_state(s_upload_button, LV_STATE_DISABLED);
    else lv_obj_remove_state(s_upload_button, LV_STATE_DISABLED);
    if (backend_busy)
        lv_obj_add_state(s_live_streaming_checkbox, LV_STATE_DISABLED);
    else lv_obj_remove_state(s_live_streaming_checkbox, LV_STATE_DISABLED);

    if (s_live_streaming_selected) {
        const pdm_live_status_t live = pdm_live_get_status();
        lv_label_set_text_fmt(s_capture_status_label,
            "Mode: Live streaming\nStream: %s | PC: %s\nCaptured: %lu / %lu\nSent: %lu\nOverruns: %lu\n%s",
            upload.live ? upload_state_text(upload.state) : "Idle",
            upload.live && upload.host_ready ? "Ready" : "Waiting",
            (unsigned long)live.sample_count, (unsigned long)AUDIO_RECORDING_SAMPLE_COUNT,
            (unsigned long)(upload.live ? upload.sent_samples : 0U),
            (unsigned long)live.overrun_count, stream_error_text(upload));
        return;
    }

    lv_label_set_text_fmt(s_capture_status_label,
        "Mode: Buffered recording\nCapture: %s\nSamples: %lu / %lu\nOverruns: %lu\nLast upload: %s (%lu / %lu)\n%s",
        recording_state_text(status), (unsigned long)status.sample_count,
        (unsigned long)AUDIO_RECORDING_SAMPLE_COUNT,
        (unsigned long)status.overrun_count, upload_state_text(upload.state),
        (unsigned long)upload.sent_samples, (unsigned long)upload.total_samples,
        recording_command_message());
}

/* Example API clients: these run in the display task, outside the GPIO ISR.
 * OK means accepted; recording_controls_update() observes actual completion. */
static void recording_button_event_callback(lv_event_t *event)
{
    (void)event;
    const pdm_recording_status_t status = pdm_recording_get_status();
    if (s_live_streaming_selected) {
        const uart_upload_status_t upload = uart_upload_get_status();
        s_last_action_upload = 1;
        s_upload_request_result = upload.live && transfer_busy(upload)
            ? uart_live_stop() : uart_live_start();
        recording_controls_update();
        return;
    }
    s_last_action_upload = 0;
    s_capture_command_result = status.state == PDM_RECORDING_ACTIVE
        ? pdm_recording_stop() : pdm_recording_start();
}

static void recording_mode_event_callback(lv_event_t *event)
{
    (void)event;
    const pdm_recording_status_t status = pdm_recording_get_status();
    const uart_upload_status_t upload = uart_upload_get_status();
    if (status.state == PDM_RECORDING_ACTIVE ||
        status.buffer_in_use || status.pending_command != PDM_RECORDING_COMMAND_NONE ||
        transfer_busy(upload)) {
        /* Restore the selected mode if a client became busy since the last
         * display update. Programmatic state changes do not emit this event. */
        if (s_live_streaming_selected)
            lv_obj_add_state(s_live_streaming_checkbox, LV_STATE_CHECKED);
        else lv_obj_remove_state(s_live_streaming_checkbox, LV_STATE_CHECKED);
        return;
    }
    s_live_streaming_selected = lv_obj_is_checked(s_live_streaming_checkbox);
    s_last_action_upload = 0;
    s_capture_command_result = PDM_RECORDING_OK;
    recording_controls_update();
}

static void recording_clear_event_callback(lv_event_t *event)
{
    (void)event;
    s_last_action_upload = 0;
    s_capture_command_result = pdm_recording_clear();
}

static void recording_upload_event_callback(lv_event_t *event)
{
    (void)event;
    s_last_action_upload = 1;
    s_upload_request_result = uart_upload_recording();
}

static void recording_controls_init(void)
{
    s_live_streaming_checkbox = lv_checkbox_create(lv_screen_active());
    s_capture_button = lv_button_create(lv_screen_active());
    s_clear_button = lv_button_create(lv_screen_active());
    s_upload_button = lv_button_create(lv_screen_active());
    if (s_live_streaming_checkbox == NULL || s_capture_button == NULL ||
        s_clear_button == NULL || s_upload_button == NULL) {
        Error_Handler();
        return;
    }
    lv_obj_set_size(s_capture_button, 180, 60);
    lv_obj_set_size(s_clear_button, 180, 60);
    lv_obj_set_size(s_upload_button, 180, 60);
    lv_obj_update_layout(label);
    lv_checkbox_set_text(s_live_streaming_checkbox, "Live streaming");
    lv_obj_align_to(s_live_streaming_checkbox, label, LV_ALIGN_OUT_TOP_MID, 0, -24);
    lv_obj_align_to(s_capture_button, label, LV_ALIGN_OUT_BOTTOM_MID, -196, 24);
    lv_obj_align_to(s_clear_button, s_capture_button, LV_ALIGN_OUT_RIGHT_MID, 16, 0);
    lv_obj_align_to(s_upload_button, s_clear_button, LV_ALIGN_OUT_RIGHT_MID, 16, 0);

    s_capture_button_label = lv_label_create(s_capture_button);
    lv_obj_t *clear_label = lv_label_create(s_clear_button);
    lv_obj_t *upload_label = lv_label_create(s_upload_button);
    s_capture_status_label = lv_label_create(lv_screen_active());
    if (s_capture_button_label == NULL || clear_label == NULL || upload_label == NULL ||
        s_capture_status_label == NULL) {
        Error_Handler();
        return;
    }
    lv_label_set_text(clear_label, "Clear recording");
    lv_label_set_text(upload_label, "Upload audio");
    lv_obj_center(clear_label);
    lv_obj_center(upload_label);
    lv_obj_center(s_capture_button_label);
    lv_obj_set_style_text_align(s_capture_status_label, LV_TEXT_ALIGN_CENTER, 0);
    recording_controls_update();
    lv_obj_align_to(s_capture_status_label, s_capture_button,
                    LV_ALIGN_OUT_BOTTOM_MID, 196, 16);

    if (lv_obj_add_event_cb(s_live_streaming_checkbox, recording_mode_event_callback,
                            LV_EVENT_VALUE_CHANGED, NULL) == NULL ||
        lv_obj_add_event_cb(s_capture_button, recording_button_event_callback,
                            LV_EVENT_PRESSED, NULL) == NULL ||
        lv_obj_add_event_cb(s_clear_button, recording_clear_event_callback,
                            LV_EVENT_PRESSED, NULL) == NULL ||
        lv_obj_add_event_cb(s_upload_button, recording_upload_event_callback,
                            LV_EVENT_PRESSED, NULL) == NULL) {
        Error_Handler();
    }
}

/* Keep panel readbacks available to GDB, including each read's status. */
static volatile struct {
  uint32_t id;
  int32_t pixel_format_status;
  uint8_t pixel_format;
  int32_t memory_access_status;
  uint8_t memory_access;
  uint32_t ltdc_framebuffer;
  uint32_t ltdc_pixel_format;
  uint32_t ltdc_line_length;
  uint32_t ltdc_line_count;
  uint32_t ltdc_error;
  uint32_t ltdc_error_callback_count;
  HAL_StatusTypeDef ltdc_config_status;
  HAL_StatusTypeDef refresh_status;
  uint32_t refresh_count;
} s_panel_debug;

void HAL_LTDC_ErrorCallback(LTDC_HandleTypeDef *hltdc)
{
    if (hltdc == m_ltdc_ptr) {
        /* ISR context: retain evidence without making any LVGL calls.
         * HAL_LTDC_ERROR_FU (0x02) identifies a pixel FIFO underrun.
         * The HAL disables that IRQ after the first underrun; this count is
         * error callback invocations, not a count of all corrupted frames. */
        s_panel_debug.ltdc_error = HAL_LTDC_GetError(hltdc);
        s_panel_debug.ltdc_error_callback_count++;
    }
}


/* NOLOAD: clear only after MX_FMC_Init(). Both LVGL and LTDC use this array.
 * The non-cacheable SDRAM MPU region covers the entire framebuffer. */
static uint32_t draw_buf[LCD_W * LCD_H]
    __attribute__((section(".sdram_framebuffer"), aligned(32)));

static HAL_StatusTypeDef display_refresh(void)
{
    /* Poll completion; no DSI IRQ handler is required for this driver. */
    __HAL_DSI_CLEAR_FLAG(m_dsi_ptr, DSI_FLAG_ER);
    __DSB();

    HAL_StatusTypeDef status = HAL_DSI_Refresh(m_dsi_ptr);
    if (status != HAL_OK) {
        return status;
    }

    const uint32_t started = HAL_GetTick();
    while (__HAL_DSI_GET_FLAG(m_dsi_ptr, DSI_FLAG_ER) == 0U) {
        if ((HAL_GetTick() - started) >= DISPLAY_REFRESH_TIMEOUT_MS) {
            return HAL_TIMEOUT;
        }
        /* Yield the display task while LTDC/DSI reads the shared buffer. */
        OTM8009A_IO_Delay(1U);
    }

    CLEAR_BIT(m_dsi_ptr->Instance->WCR, DSI_WCR_LTDCEN);
    __HAL_DSI_CLEAR_FLAG(m_dsi_ptr, DSI_FLAG_ER);
    s_panel_debug.refresh_count++;
    return HAL_OK;
}

static void display_flush(
		lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {

    (void)area;
    (void)px_map;

    /* DIRECT mode has already drawn into the LTDC framebuffer. Present once
     * all invalid areas are rendered, then release it only after transfer. */
    if (lv_display_flush_is_last(disp)) {
        s_panel_debug.refresh_status = display_refresh();
        if (s_panel_debug.refresh_status != HAL_OK) {
            Error_Handler();
            return;
        }
    }

    lv_display_flush_ready(disp);
}

void LVGL_Init(void)
{
    lv_init();
    lv_tick_set_cb(HAL_GetTick);

    lv_display_t *disp =
        lv_display_create(LCD_W, LCD_H);
    if (disp == NULL) {
        Error_Handler();
        return;
    }

    lv_display_set_color_format(
        disp, LV_COLOR_FORMAT_ARGB8888);

    lv_display_set_buffers(
        disp,
        draw_buf,
        NULL,
        sizeof(draw_buf),
        LV_DISPLAY_RENDER_MODE_DIRECT);

    lv_display_set_flush_cb(disp, display_flush);

    label = lv_label_create(lv_screen_active());
    if (label == NULL) {
        Error_Handler();
        return;
    }

    lv_label_set_text(label, "Szia Agi!");
    lv_obj_center(label);

    recording_controls_init();
    touch_init();
}


static void sdram_sanity_check(void) {

  sdram_ptr[0] = 0xDEADBEEF;
  sdram_ptr[1] = 0xCAFEBABE;
  sdram_ptr[2] = 0xFEEDFACE;
  sdram_ptr[3] = 0xBAADF00D;

  // read back: 
  uint32_t val0 = sdram_ptr[0];
  uint32_t val1 = sdram_ptr[1];
  uint32_t val2 = sdram_ptr[2];
  uint32_t val3 = sdram_ptr[3];

  if(val0 != 0xDEADBEEF || val1 != 0xCAFEBABE || val2 != 0xFEEDFACE || val3 != 0xBAADF00D) {
    // SDRAM test failed
    Error_Handler();
  }

  const int SDRAM_SIZE = (16UL * 1024 * 1024); 
  const uint32_t words = SDRAM_SIZE / sizeof(uint32_t);

  // Write address-dependent patterns
  for (uint32_t i = 0; i < words; i++)
  {
    sdram_ptr[i] = 0xA5A50000UL ^ i;
  }

  // Verify all addresses
  for (uint32_t i = 0; i < words; i++) {
    if (sdram_ptr[i] != (0xA5A50000UL ^ i)) {
      Error_Handler();
    }
  }

}



static HAL_StatusTypeDef Framebuffer_Config(void) {
  LTDC_LayerCfgTypeDef layer = {0};

  layer.WindowX0 = 0;
  layer.WindowX1 = LCD_W;
  layer.WindowY0 = 0;
  layer.WindowY1 = LCD_H;

  layer.PixelFormat = LTDC_PIXEL_FORMAT_ARGB8888;
  layer.FBStartAdress = (uint32_t)(uintptr_t)draw_buf;

  layer.Alpha = 255;
  layer.Alpha0 = 0;

  layer.BlendingFactor1 =
      LTDC_BLENDING_FACTOR1_PAxCA;
  layer.BlendingFactor2 =
      LTDC_BLENDING_FACTOR2_PAxCA;

  layer.ImageWidth = LCD_W;
  layer.ImageHeight = LCD_H;

  /* In adapted command mode, the wrapper can halt the LTDC clock. The HAL
     reads LTDC registers to calculate the layer window, so release the wrapper
     while programming and reloading the layer. */
  __HAL_DSI_WRAPPER_DISABLE(m_dsi_ptr);

  HAL_StatusTypeDef res = HAL_LTDC_ConfigLayer(m_ltdc_ptr, &layer, 0);
  if (res == HAL_OK)
  {
    const uint32_t reload_start = HAL_GetTick();
    while ((m_ltdc_ptr->Instance->SRCR & LTDC_SRCR_IMR) != 0U)
    {
      if ((HAL_GetTick() - reload_start) >= 100U)
      {
        res = HAL_TIMEOUT;
        break;
      }
    }
  }

  /* Snapshot while the registers are readable; inspect these after refresh. */
  s_panel_debug.ltdc_framebuffer = LTDC_LAYER(m_ltdc_ptr, 0)->CFBAR;
  s_panel_debug.ltdc_pixel_format = LTDC_LAYER(m_ltdc_ptr, 0)->PFCR;
  s_panel_debug.ltdc_line_length = LTDC_LAYER(m_ltdc_ptr, 0)->CFBLR;
  s_panel_debug.ltdc_line_count = LTDC_LAYER(m_ltdc_ptr, 0)->CFBLNR;
  s_panel_debug.ltdc_config_status = res;
  /* Include any errors raised before this driver registered its LTDC handle. */
  s_panel_debug.ltdc_error = HAL_LTDC_GetError(m_ltdc_ptr);

  __HAL_DSI_WRAPPER_ENABLE(m_dsi_ptr);

  return res;
}


static void Framebuffer_Fill(uint8_t color_shift) {

  color_shift %= 3; // Limit to 3

  for (uint32_t y = 0; y < LCD_H; y++)
  {
    for (uint32_t x = 0; x < LCD_W; x++)
    {
      uint32_t color;

      if (x < LCD_W / 3) {
        color = (0xFF000000 | (0xFF << (((color_shift + 0) % 3) * 8))); 
      }
      else if (x < 2 * LCD_W / 3) {
        color = (0xFF000000 | (0xFF << (((color_shift + 1) % 3) * 8))); 
      }
      else {
        color = (0xFF000000 | (0xFF << (((color_shift + 2) % 3) * 8))); 
      }

      sdram_ptr[y * LCD_W + x] = color;
    }
  }
}





void display_init(LTDC_HandleTypeDef * f_ltdc_ptr, DSI_HandleTypeDef * f_dsi_ptr) {

  if(f_ltdc_ptr == NULL || f_dsi_ptr == NULL) {
    Error_Handler();
  }

  m_ltdc_ptr = f_ltdc_ptr;
  m_dsi_ptr = f_dsi_ptr;

  /* Own the refresh cycle: automatic refresh could read the single buffer
     while LVGL modifies it. Completion is polled by display_refresh(). */
  CLEAR_BIT(m_dsi_ptr->Instance->WCFGR, DSI_WCFGR_AR);
  __HAL_DSI_DISABLE_IT(m_dsi_ptr, DSI_IT_TE | DSI_IT_ER);

  //sdram_sanity_check();

  /* FMC/SDRAM initialization in main() precedes creation of this task. */
  memset(draw_buf, 0, sizeof(draw_buf));

  /* Use the platform delay callback during startup or from an RTOS task. */
  HAL_GPIO_WritePin(DSI_RESET_GPIO_Port, DSI_RESET_Pin, GPIO_PIN_SET);
  OTM8009A_IO_Delay(10U);

  /* Send the panel's initialization sequence in low-power DCS mode. */
  DSI_LPCmdTypeDef panel_commands = {0};
  panel_commands.LPDcsShortWriteNoP = DSI_LP_DSW0P_ENABLE;
  panel_commands.LPDcsShortWriteOneP = DSI_LP_DSW1P_ENABLE;
  panel_commands.LPDcsLongWrite = DSI_LP_DLW_ENABLE;
  panel_commands.LPDcsShortReadNoP = DSI_LP_DSR0P_ENABLE;
  panel_commands.LPMaxReadPacket = DSI_LP_MRDP_ENABLE;
  if (HAL_DSI_ConfigCommand(m_dsi_ptr, &panel_commands) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_DSI_Start(m_dsi_ptr) != HAL_OK)
  {
    Error_Handler();
  }

  OTM8009A_Init(OTM8009A_FORMAT_RGB888,
              OTM8009A_ORIENTATION_LANDSCAPE);

  const uint32_t lcd_dev_ID = OTM8009A_ReadID(); 
  (void) lcd_dev_ID;

  s_panel_debug.id = lcd_dev_ID;

  uint8_t register_value = 0U;
  s_panel_debug.pixel_format_status =
      DSI_IO_ReadCmd(OTM8009A_CMD_RDDCOLMOD, &register_value, 1U);
  s_panel_debug.pixel_format = register_value;

  register_value = 0U;
  s_panel_debug.memory_access_status =
      DSI_IO_ReadCmd(OTM8009A_CMD_RDDMADCTL, &register_value, 1U);
  s_panel_debug.memory_access = register_value;

  /* Break here to inspect s_panel_debug before starting pixel transfers. */
  __asm("nop"); 

  /* Restore high-speed writes while keeping reads in low-power mode. */
  panel_commands.LPDcsShortWriteNoP = DSI_LP_DSW0P_DISABLE;
  panel_commands.LPDcsShortWriteOneP = DSI_LP_DSW1P_DISABLE;
  panel_commands.LPDcsLongWrite = DSI_LP_DLW_DISABLE;
  if (HAL_DSI_ConfigCommand(m_dsi_ptr, &panel_commands) != HAL_OK)
  {
    Error_Handler();
  }

  if (Framebuffer_Config() != HAL_OK)
  {
    Error_Handler();
  }


  LVGL_Init();

  lv_timer_handler();


  return;
}


void display_cyclic_exec_funciton(uint8_t data) {

  static uint16_t dot_shift = 0U;
  static uint8_t count_up_flag = 0; 
  static uint16_t step_size = 5;

  if(m_ltdc_ptr == NULL || m_dsi_ptr == NULL) {
    Error_Handler();
  }

  if(label == NULL) {
    Error_Handler();
  }


  /*if (count_up_flag == 0) {
    dot_shift += step_size;
    if (dot_shift >= LCD_W - 20) {
      count_up_flag = 1;
    }
  } else {
    if (dot_shift <= step_size) {
      count_up_flag = 0;
    }
    dot_shift -= step_size;
  }

  move_dot(sdram_ptr, dot_shift, 0, 0xFFFFFFFF);
  HAL_DSI_Refresh(m_dsi_ptr);*/
 

  static uint16_t test_cnt = 0; 
  char buffer[64];
  sprintf(buffer, "Szia Agi! %u %u", test_cnt++, data);

  lv_label_set_text(label, buffer);

  touch_process();
  recording_controls_update();

  lv_timer_handler();

  return;
} 

