#include "display/lcd_touch.h"

#include <cmath>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char* TAG = "LcdTouch";

// Gesture thresholds
static constexpr int      SWIPE_MIN_DISTANCE_PX      = 30;   // pixels to qualify as swipe
static constexpr uint32_t TAP_MAX_HOLD_MS             = 300;  // max hold for a tap
static constexpr uint32_t LONG_PRESS_MIN_MS           = 600;  // min hold for long press
static constexpr uint32_t DOUBLE_TAP_MAX_INTERVAL_MS  = 350;  // window to detect second tap

I2cLcdTouch::I2cLcdTouch(esp_lcd_touch_handle_t tp_handle,
                          esp_lcd_panel_io_handle_t tp_io_handle,
                          int width, int height,
                          bool swap_xy, bool mirror_x, bool mirror_y)
    : tp_handle_(tp_handle),
      tp_io_handle_(tp_io_handle),
      width_(width),
      height_(height),
      swap_xy_(swap_xy),
      mirror_x_(mirror_x),
      mirror_y_(mirror_y)
{
    // Task is started after both callbacks are set
}

I2cLcdTouch::~I2cLcdTouch() {
    if (task_handle_) {
        vTaskDelete(task_handle_);
        task_handle_ = nullptr;
    }
}

void I2cLcdTouch::SetInterruptCallback(std::function<bool()> cb) {
    interrupt_cb_ = std::move(cb);
}

void I2cLcdTouch::SetGestureCallback(std::function<void(TouchGesture, int16_t, int16_t)> cb) {
    gesture_cb_ = std::move(cb);
    if (!task_handle_ && gesture_cb_ && interrupt_cb_) {
        xTaskCreate(TouchTask, "lcd_touch", 4096, this, 5, &task_handle_);
    }
}

void I2cLcdTouch::TouchTask(void* arg) {
    static_cast<I2cLcdTouch*>(arg)->RunTouchTask();
}

void I2cLcdTouch::RunTouchTask() {
    static constexpr uint8_t MAX_TOUCH_POINTS = 1;
    uint16_t raw_x[MAX_TOUCH_POINTS] = {}, raw_y[MAX_TOUCH_POINTS] = {};
    uint16_t strength[MAX_TOUCH_POINTS] = {};
    uint8_t  num_points = 0;

    while (true) {
        // Block until touch ISR fires
        if (!interrupt_cb_()) {
            continue;
        }

        // Read touch-down coordinates
        esp_lcd_touch_read_data(tp_handle_);
        num_points = 0;
        if (!esp_lcd_touch_get_coordinates(tp_handle_, raw_x, raw_y, strength,
                                           &num_points, MAX_TOUCH_POINTS)
            || num_points == 0) {
            continue;
        }
        int16_t    down_x    = (int16_t)raw_x[0];
        int16_t    down_y    = (int16_t)raw_y[0];
        // Apply mirrors in landscape space (AFTER driver has already done swap_xy)
        if (mirror_x_) down_x = (int16_t)(width_  - 1) - down_x;
        if (mirror_y_) down_y = (int16_t)(height_ - 1) - down_y;
        TickType_t down_tick = xTaskGetTickCount();

        // Poll until finger lifts; track last known position
        int16_t up_x = down_x, up_y = down_y;
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(16));
            esp_lcd_touch_read_data(tp_handle_);
            num_points = 0;
            bool got = esp_lcd_touch_get_coordinates(tp_handle_, raw_x, raw_y, strength,
                                                     &num_points, MAX_TOUCH_POINTS);
            if (got && num_points > 0) {
                up_x = (int16_t)raw_x[0];
                up_y = (int16_t)raw_y[0];
                if (mirror_x_) up_x = (int16_t)(width_  - 1) - up_x;
                if (mirror_y_) up_y = (int16_t)(height_ - 1) - up_y;
            } else {
                break; // finger lifted
            }
        }

        TickType_t up_tick = xTaskGetTickCount();
        uint32_t   hold_ms = (uint32_t)((up_tick - down_tick) * portTICK_PERIOD_MS);

        if (!gesture_cb_) {
            continue;
        }

        int dx   = (int)up_x - (int)down_x;
        int dy   = (int)up_y - (int)down_y;
        // Mirroring inverts the sign of deltas — correct so swipe direction matches physical motion
        if (mirror_x_) dx = -dx;
        if (mirror_y_) dy = -dy;
        int dist = (int)sqrtf((float)(dx * dx + dy * dy));

        if (hold_ms >= LONG_PRESS_MIN_MS && dist < SWIPE_MIN_DISTANCE_PX) {
            gesture_cb_(TOUCH_GESTURE_LONG_PRESS, down_x, down_y);

        } else if (dist >= SWIPE_MIN_DISTANCE_PX && hold_ms < LONG_PRESS_MIN_MS) {
            TouchGesture swipe;
            if (abs(dx) >= abs(dy)) {
                swipe = (dx > 0) ? TOUCH_GESTURE_SWIPE_RIGHT : TOUCH_GESTURE_SWIPE_LEFT;
            } else {
                swipe = (dy > 0) ? TOUCH_GESTURE_SWIPE_DOWN : TOUCH_GESTURE_SWIPE_UP;
            }
            gesture_cb_(swipe, down_x, down_y);

        } else if (hold_ms < TAP_MAX_HOLD_MS) {
            // Double-tap: if previous tap was recent, fire DOUBLE_TAP instead.
            // TAP is fired immediately; 2nd tap within window upgrades to DOUBLE_TAP.
            uint32_t gap_ms = (last_tap_tick_ != 0)
                ? (uint32_t)((up_tick - last_tap_tick_) * portTICK_PERIOD_MS) : UINT32_MAX;

            if (gap_ms <= DOUBLE_TAP_MAX_INTERVAL_MS) {
                last_tap_tick_ = 0;  // consume so 3rd tap is fresh
                gesture_cb_(TOUCH_GESTURE_DOUBLE_TAP, down_x, down_y);
            } else {
                last_tap_tick_ = up_tick;
                gesture_cb_(TOUCH_GESTURE_TAP, down_x, down_y);
            }
        }
    }
}
