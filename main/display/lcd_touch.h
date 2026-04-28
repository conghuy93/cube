#pragma once

#include <functional>
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_lcd_touch.h>
#include <esp_lcd_panel_io.h>

enum TouchGesture {
    TOUCH_GESTURE_NONE = 0,
    TOUCH_GESTURE_TAP,
    TOUCH_GESTURE_DOUBLE_TAP,
    TOUCH_GESTURE_LONG_PRESS,
    TOUCH_GESTURE_SWIPE_UP,
    TOUCH_GESTURE_SWIPE_DOWN,
    TOUCH_GESTURE_SWIPE_LEFT,
    TOUCH_GESTURE_SWIPE_RIGHT,
};

class LcdTouch {
public:
    virtual ~LcdTouch() = default;
    virtual void SetInterruptCallback(std::function<bool()> cb) = 0;
    virtual void SetGestureCallback(std::function<void(TouchGesture, int16_t, int16_t)> cb) = 0;
};

class I2cLcdTouch : public LcdTouch {
public:
    I2cLcdTouch(esp_lcd_touch_handle_t tp_handle,
                esp_lcd_panel_io_handle_t tp_io_handle,
                int width, int height,
                bool swap_xy, bool mirror_x, bool mirror_y);
    ~I2cLcdTouch() override;

    void SetInterruptCallback(std::function<bool()> cb) override;
    void SetGestureCallback(std::function<void(TouchGesture, int16_t, int16_t)> cb) override;

private:
    static void TouchTask(void* arg);
    void RunTouchTask();

    esp_lcd_touch_handle_t    tp_handle_;
    esp_lcd_panel_io_handle_t tp_io_handle_;
    int   width_;
    int   height_;
    bool  swap_xy_;
    bool  mirror_x_;
    bool  mirror_y_;

    std::function<bool()> interrupt_cb_;
    std::function<void(TouchGesture, int16_t, int16_t)> gesture_cb_;

    TaskHandle_t task_handle_ = nullptr;

    // Double-tap tracking
    TickType_t last_tap_tick_ = 0;
};
