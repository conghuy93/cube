#pragma once

#include <lvgl.h>
#include <esp_timer.h>
#include <functional>

/**
 * PomodoroTimer — dual-card Pomodoro for 240×240 TFT.
 *
 * Layout:
 *   Header: pause icon (top-left) + "POMODORO" title (top-center)
 *   Left card (114×194): FOCUS arc + countdown
 *   Right card (114×194): BREAK arc + countdown
 *   Footer: reset icon (bottom-left) + cycle counter (bottom-center)
 *
 * Button mapping (handled externally):
 *   BOOT click         → TogglePause()
 *   BOOT long-press    → back to menu  (handled in board file)
 *   Vol- click         → Reset()
 *
 * Audio: register OnFocusEnd() callback; caller plays pomodoro.mp3.
 */
class PomodoroTimer {
public:
    PomodoroTimer()  = default;
    ~PomodoroTimer() { Deinitialize(); }

    void Initialize(lv_obj_t* screen);
    void Deinitialize();
    void Show();
    void Hide();
    bool IsVisible() const { return visible_; }
    void TogglePause();
    void Reset();
    void OnFocusEnd(std::function<void()> cb) { on_focus_end_ = cb; }
    bool IsRunning() const { return state_ == State::RUNNING; }

private:
    static constexpr int kFocusSec  = 20 * 60;  // 20 minutes
    static constexpr int kBreakSec  =  5 * 60;  //  5 minutes
    static constexpr int kMaxCycles = 4;

    // ── Colour palette ─────────────────────────────────────────────────────
    static constexpr uint32_t kColBg         = 0x0A0F1E;
    static constexpr uint32_t kColBgGrad     = 0x111827;
    static constexpr uint32_t kColFocus      = 0xFF6B35;  // warm orange
    static constexpr uint32_t kColBreak      = 0x26C6DA;  // cool teal
    static constexpr uint32_t kColDim        = 0x1C2840;
    static constexpr uint32_t kColText       = 0xF5F6FA;
    static constexpr uint32_t kColTextDim    = 0x3A4A65;
    static constexpr uint32_t kColCardActive = 0x111D35;
    static constexpr uint32_t kColCardDim    = 0x080D1A;
    static constexpr uint32_t kColBorder     = 0x1C2840;

    // ── State ──────────────────────────────────────────────────────────────
    enum class Phase { FOCUS, BREAK };
    enum class State { IDLE, RUNNING, PAUSED };

    Phase phase_    = Phase::FOCUS;
    State state_    = State::IDLE;
    int   sec_left_ = kFocusSec;
    int   cycle_    = 1;
    bool  visible_  = false;

    std::function<void()> on_focus_end_;
    esp_timer_handle_t    timer_handle_ = nullptr;

    // ── LVGL objects ───────────────────────────────────────────────────────
    lv_obj_t* panel_       = nullptr;
    lv_obj_t* focus_card_  = nullptr;
    lv_obj_t* break_card_  = nullptr;
    lv_obj_t* focus_arc_   = nullptr;
    lv_obj_t* break_arc_   = nullptr;
    lv_obj_t* focus_time_  = nullptr;
    lv_obj_t* break_time_  = nullptr;
    lv_obj_t* focus_label_ = nullptr;
    lv_obj_t* break_label_ = nullptr;
    lv_obj_t* pause_icon_  = nullptr;
    lv_obj_t* reset_icon_  = nullptr;
    lv_obj_t* cycle_label_ = nullptr;

    // ── Helpers ────────────────────────────────────────────────────────────
    void BuildUI(lv_obj_t* screen);
    void RefreshUI();
    void StartCountdown();
    void StopCountdown();
    void Tick();
    static void OnTick(void* arg);
    static void FormatTime(char* buf, int len, int secs);
    lv_obj_t* MakeCard(lv_obj_t* parent, int x, int y, int w, int h);
    lv_obj_t* MakeProgressArc(lv_obj_t* card, uint32_t active_col);
    void ApplyCardActive(lv_obj_t* card, lv_obj_t* arc,
                         lv_obj_t* time_lbl, lv_obj_t* label,
                         bool active, uint32_t active_col,
                         int total_sec, int sec_left);
};
