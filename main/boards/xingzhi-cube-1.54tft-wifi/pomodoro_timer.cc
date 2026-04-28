#include "pomodoro_timer.h"

#include <esp_lvgl_port.h>
#include <esp_log.h>
#include <cstdio>
#include <cstring>

static const char* TAG = "PomodoroTimer";

// ─── Lifecycle ───────────────────────────────────────────────────────────────

void PomodoroTimer::Initialize(lv_obj_t* screen) {
    BuildUI(screen);

    esp_timer_create_args_t ta = {};
    ta.callback        = OnTick;
    ta.arg             = this;
    ta.name            = "pomodoro_tick";
    ta.dispatch_method = ESP_TIMER_TASK;
    esp_timer_create(&ta, &timer_handle_);
    ESP_LOGI(TAG, "Initialized");
}

void PomodoroTimer::Deinitialize() {
    StopCountdown();
    if (timer_handle_) {
        esp_timer_delete(timer_handle_);
        timer_handle_ = nullptr;
    }
    if (panel_) {
        lvgl_port_lock(0);
        lv_obj_delete(panel_);
        lvgl_port_unlock();
        panel_ = focus_card_ = break_card_ = nullptr;
        focus_arc_ = break_arc_ = nullptr;
        focus_time_ = break_time_ = nullptr;
        focus_label_ = break_label_ = nullptr;
        pause_icon_ = reset_icon_ = cycle_label_ = nullptr;
    }
}

// ─── Show / Hide ─────────────────────────────────────────────────────────────

void PomodoroTimer::Show() {
    if (!panel_) return;
    visible_ = true;
    lvgl_port_lock(0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    lvgl_port_unlock();
    if (state_ == State::IDLE) {
        state_    = State::RUNNING;
        sec_left_ = kFocusSec;
        StartCountdown();
    }
    RefreshUI();
}

void PomodoroTimer::Hide() {
    visible_ = false;
    if (panel_) {
        lvgl_port_lock(0);
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
    }
}

// ─── Controls ────────────────────────────────────────────────────────────────

void PomodoroTimer::TogglePause() {
    if (state_ == State::RUNNING) {
        state_ = State::PAUSED;
        StopCountdown();
        ESP_LOGI(TAG, "Paused (%s %d s left)",
                 phase_ == Phase::FOCUS ? "FOCUS" : "BREAK", sec_left_);
    } else if (state_ == State::PAUSED) {
        state_ = State::RUNNING;
        StartCountdown();
        ESP_LOGI(TAG, "Resumed");
    }
    RefreshUI();
}

void PomodoroTimer::Reset() {
    StopCountdown();
    phase_    = Phase::FOCUS;
    state_    = State::RUNNING;
    sec_left_ = kFocusSec;
    cycle_    = 1;
    StartCountdown();
    RefreshUI();
    ESP_LOGI(TAG, "Reset -> FOCUS cycle 1/%d", kMaxCycles);
}

// ─── UI Construction ─────────────────────────────────────────────────────────

lv_obj_t* PomodoroTimer::MakeCard(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_size(card, w, h);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(kColCardDim), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(kColBorder), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

lv_obj_t* PomodoroTimer::MakeProgressArc(lv_obj_t* card, uint32_t active_col) {
    static constexpr int kArcSize = 88;

    lv_obj_t* arc = lv_arc_create(card);
    lv_obj_set_size(arc, kArcSize, kArcSize);
    lv_obj_align(arc, LV_ALIGN_CENTER, 0, -14);

    lv_arc_set_rotation(arc, 270);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_range(arc, 0, 1000);
    lv_arc_set_value(arc, 1000);

    lv_obj_set_style_arc_width(arc, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(kColDim), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_MAIN);

    lv_obj_set_style_arc_width(arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(active_col), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);

    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);

    return arc;
}

void PomodoroTimer::BuildUI(lv_obj_t* screen) {
    lvgl_port_lock(0);

    // Root panel
    panel_ = lv_obj_create(screen);
    lv_obj_set_size(panel_, 240, 240);
    lv_obj_align(panel_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(panel_, lv_color_hex(kColBg), 0);
    lv_obj_set_style_bg_grad_color(panel_, lv_color_hex(kColBgGrad), 0);
    lv_obj_set_style_bg_grad_dir(panel_, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel_, 0, 0);
    lv_obj_set_style_radius(panel_, 0, 0);
    lv_obj_set_style_pad_all(panel_, 0, 0);
    lv_obj_clear_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);

    // Header: pause icon (top-left) + title (top-center)
    pause_icon_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(pause_icon_, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(pause_icon_, lv_color_hex(kColText), 0);
    lv_label_set_text(pause_icon_, LV_SYMBOL_PAUSE);
    lv_obj_align(pause_icon_, LV_ALIGN_TOP_LEFT, 8, 4);

    lv_obj_t* title = lv_label_create(panel_);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0x607D9B), 0);
    lv_label_set_text(title, "POMODORO");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    // FOCUS card (left)
    focus_card_ = MakeCard(panel_, 3, 22, 114, 194);
    focus_arc_  = MakeProgressArc(focus_card_, kColFocus);

    focus_time_ = lv_label_create(focus_card_);
    lv_obj_set_style_text_font(focus_time_, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(focus_time_, lv_color_hex(kColText), 0);
    lv_label_set_text(focus_time_, "20:00");
    lv_obj_align(focus_time_, LV_ALIGN_CENTER, 0, -14);

    focus_label_ = lv_label_create(focus_card_);
    lv_obj_set_style_text_font(focus_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(focus_label_, lv_color_hex(kColFocus), 0);
    lv_label_set_text(focus_label_, "FOCUS");
    lv_obj_align(focus_label_, LV_ALIGN_CENTER, 0, 40);

    // BREAK card (right)
    break_card_ = MakeCard(panel_, 123, 22, 114, 194);
    break_arc_  = MakeProgressArc(break_card_, kColBreak);

    break_time_ = lv_label_create(break_card_);
    lv_obj_set_style_text_font(break_time_, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(break_time_, lv_color_hex(kColText), 0);
    lv_label_set_text(break_time_, " 5:00");
    lv_obj_align(break_time_, LV_ALIGN_CENTER, 0, -14);

    break_label_ = lv_label_create(break_card_);
    lv_obj_set_style_text_font(break_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(break_label_, lv_color_hex(kColBreak), 0);
    lv_label_set_text(break_label_, "BREAK");
    lv_obj_align(break_label_, LV_ALIGN_CENTER, 0, 40);

    // Footer: reset icon (bottom-left) + cycle counter (bottom-center)
    reset_icon_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(reset_icon_, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(reset_icon_, lv_color_hex(0x4A6A8A), 0);
    lv_label_set_text(reset_icon_, LV_SYMBOL_LOOP);
    lv_obj_align(reset_icon_, LV_ALIGN_BOTTOM_LEFT, 8, -4);

    cycle_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(cycle_label_, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(cycle_label_, lv_color_hex(0x607D9B), 0);
    lv_label_set_text(cycle_label_, "1/4");
    lv_obj_align(cycle_label_, LV_ALIGN_BOTTOM_MID, 0, -4);

    lvgl_port_unlock();
}

// ─── Timer ───────────────────────────────────────────────────────────────────

void PomodoroTimer::StartCountdown() {
    if (!timer_handle_) return;
    esp_timer_start_periodic(timer_handle_, 1000000ULL);
}

void PomodoroTimer::StopCountdown() {
    if (!timer_handle_) return;
    esp_timer_stop(timer_handle_);
}

/*static*/ void PomodoroTimer::OnTick(void* arg) {
    static_cast<PomodoroTimer*>(arg)->Tick();
}

void PomodoroTimer::Tick() {
    if (state_ != State::RUNNING) return;
    sec_left_--;

    if (sec_left_ > 0) {
        RefreshUI();
        return;
    }

    StopCountdown();

    if (phase_ == Phase::FOCUS) {
        ESP_LOGI(TAG, "Focus done -> Break (cycle %d/%d)", cycle_, kMaxCycles);
        if (on_focus_end_) on_focus_end_();
        phase_    = Phase::BREAK;
        sec_left_ = kBreakSec;
        state_    = State::RUNNING;
        StartCountdown();
    } else {
        if (cycle_ >= kMaxCycles) {
            state_    = State::IDLE;
            sec_left_ = 0;
            ESP_LOGI(TAG, "All %d cycles complete!", kMaxCycles);
        } else {
            cycle_++;
            phase_    = Phase::FOCUS;
            sec_left_ = kFocusSec;
            state_    = State::RUNNING;
            StartCountdown();
            ESP_LOGI(TAG, "Break done -> Focus cycle %d/%d", cycle_, kMaxCycles);
        }
    }
    RefreshUI();
}

// ─── UI Refresh ──────────────────────────────────────────────────────────────

/*static*/ void PomodoroTimer::FormatTime(char* buf, int len, int secs) {
    if (secs < 0) secs = 0;
    snprintf(buf, len, "%d:%02d", secs / 60, secs % 60);
}

void PomodoroTimer::ApplyCardActive(lv_obj_t* card, lv_obj_t* arc,
                                     lv_obj_t* time_lbl, lv_obj_t* label,
                                     bool active, uint32_t active_col,
                                     int total_sec, int sec_left) {
    if (active) {
        lv_obj_set_style_bg_color(card, lv_color_hex(kColCardActive), 0);
        lv_obj_set_style_border_color(card, lv_color_hex(active_col), 0);
        lv_obj_set_style_border_opa(card, LV_OPA_60, 0);
        lv_obj_set_style_border_width(card, 1, 0);
    } else {
        lv_obj_set_style_bg_color(card, lv_color_hex(kColCardDim), 0);
        lv_obj_set_style_border_color(card, lv_color_hex(kColBorder), 0);
        lv_obj_set_style_border_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, 1, 0);
    }

    if (arc) {
        int val = (total_sec > 0) ? (sec_left * 1000 / total_sec) : 0;
        lv_arc_set_value(arc, val);
        lv_obj_set_style_arc_opa(arc,
            active ? LV_OPA_COVER : LV_OPA_30, LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(arc,
            active ? LV_OPA_50   : LV_OPA_10, LV_PART_MAIN);
    }

    if (time_lbl) {
        char buf[8];
        FormatTime(buf, sizeof(buf), sec_left);
        lv_label_set_text(time_lbl, buf);
        lv_obj_set_style_text_color(time_lbl,
            active ? lv_color_hex(kColText) : lv_color_hex(kColTextDim), 0);
    }

    if (label) {
        lv_obj_set_style_text_color(label,
            active ? lv_color_hex(active_col) : lv_color_hex(kColTextDim), 0);
    }
}

void PomodoroTimer::RefreshUI() {
    if (!panel_) return;

    bool focus_active = (phase_ == Phase::FOCUS);
    bool is_running   = (state_ == State::RUNNING);

    lvgl_port_lock(0);

    if (pause_icon_) {
        lv_label_set_text(pause_icon_,
            is_running ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        lv_obj_set_style_text_color(pause_icon_,
            is_running ? lv_color_hex(kColText) : lv_color_hex(0x607D9B), 0);
    }

    if (cycle_label_) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d/%d", cycle_, kMaxCycles);
        lv_label_set_text(cycle_label_, buf);
        lv_obj_set_style_text_color(cycle_label_,
            (state_ == State::IDLE)
                ? lv_color_hex(kColFocus)
                : lv_color_hex(0x607D9B), 0);
    }

    if (focus_card_ && focus_arc_ && focus_time_ && focus_label_) {
        int disp = focus_active ? sec_left_ : kFocusSec;
        ApplyCardActive(focus_card_, focus_arc_, focus_time_, focus_label_,
                        focus_active, kColFocus, kFocusSec, disp);
    }

    if (break_card_ && break_arc_ && break_time_ && break_label_) {
        int disp = !focus_active ? sec_left_ : kBreakSec;
        ApplyCardActive(break_card_, break_arc_, break_time_, break_label_,
                        !focus_active, kColBreak, kBreakSec, disp);
    }

    lvgl_port_unlock();
}