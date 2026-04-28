#ifndef _PC_INFO_DISPLAY_H_
#define _PC_INFO_DISPLAY_H_

#include <string>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <lvgl.h>

/**
 * PC Info Display — Multi-theme dashboard for 240×320 TFT
 *
 * Theme 1: "Gauge" — 4 arc gauges (CPU/GPU/RAM/SSD) + clock + FPS
 * Theme 2: "Card"  — Modern card layout (CPU/GPU/RAM/Network/Storage)
 *                     matching the desktop monitoring app style.
 *
 * Tap anywhere to cycle themes. Selection saved in NVS.
 * Polls /screen/stats JSON from the PC-side server.
 */
class PcInfoDisplay {
public:
    enum Theme { THEME_GAUGE = 0, THEME_CARD = 1, THEME_COUNT };

    PcInfoDisplay(int display_width, int display_height);
    ~PcInfoDisplay();

    void SetServerUrl(const std::string& url) { server_url_ = url; }

    void Create();
    void Show(bool show);
    bool IsVisible() const { return visible_; }
    void Start();
    void Stop();
    void CycleTheme();

private:
    int display_width_;
    int display_height_;
    std::string server_url_ = "http://192.168.0.216:8001";
    bool visible_ = false;
    bool created_ = false;
    Theme current_theme_ = THEME_GAUGE;

    // Root panel (always exists)
    lv_obj_t* panel_ = nullptr;

    // ── Theme 1: Gauge ─────────────────────────────────────────
    lv_obj_t* t1_panel_ = nullptr;
    static constexpr int CARD_COUNT = 4;
    enum CardId { CARD_CPU = 0, CARD_GPU, CARD_RAM, CARD_SSD };

    lv_obj_t* card_arcs_[CARD_COUNT] = {};
    lv_obj_t* card_values_[CARD_COUNT] = {};
    lv_obj_t* card_names_[CARD_COUNT] = {};
    lv_obj_t* card_sub1_[CARD_COUNT] = {};
    lv_obj_t* card_sub2_[CARD_COUNT] = {};
    uint32_t card_colors_[CARD_COUNT] = {};

    lv_obj_t* live_dot_ = nullptr;
    lv_obj_t* live_label_ = nullptr;
    lv_obj_t* fps_label_ = nullptr;
    lv_obj_t* clock_bg_ = nullptr;
    lv_obj_t* clock_label_ = nullptr;

    // ── Theme 2: Card (modern dashboard) ───────────────────────
    lv_obj_t* t2_panel_ = nullptr;

    // CPU card
    lv_obj_t* t2_cpu_arc_ = nullptr;
    lv_obj_t* t2_cpu_pct_ = nullptr;
    lv_obj_t* t2_cpu_temp_ = nullptr;
    lv_obj_t* t2_cpu_clock_ = nullptr;
    lv_obj_t* t2_cpu_fan_ = nullptr;
    lv_obj_t* t2_cpu_load_label_ = nullptr;

    // GPU card
    lv_obj_t* t2_gpu_arc_ = nullptr;
    lv_obj_t* t2_gpu_pct_ = nullptr;
    lv_obj_t* t2_gpu_temp_ = nullptr;
    lv_obj_t* t2_gpu_clock_ = nullptr;
    lv_obj_t* t2_gpu_fan_ = nullptr;
    lv_obj_t* t2_gpu_load_label_ = nullptr;

    // RAM card
    lv_obj_t* t2_ram_arc_ = nullptr;
    lv_obj_t* t2_ram_pct_ = nullptr;
    lv_obj_t* t2_ram_info_ = nullptr;
    lv_obj_t* t2_ram_load_label_ = nullptr;

    // Network card
    lv_obj_t* t2_net_up_ = nullptr;
    lv_obj_t* t2_net_down_ = nullptr;

    // Storage card
    lv_obj_t* t2_stor_bar1_ = nullptr;
    lv_obj_t* t2_stor_label1_ = nullptr;
    lv_obj_t* t2_stor_bar2_ = nullptr;
    lv_obj_t* t2_stor_label2_ = nullptr;

    // ── Common ─────────────────────────────────────────────────
    TaskHandle_t poll_task_ = nullptr;
    volatile bool stop_requested_ = false;
    esp_timer_handle_t ui_timer_ = nullptr;
    lv_coord_t swipe_start_x_ = 0;  // for manual swipe detection
    lv_coord_t swipe_last_x_  = 0;
    double prev_net_sent_raw_ = -1.0;  // cumulative bytes from previous poll
    double prev_net_recv_raw_ = -1.0;

    struct PcStats {
        float cpu_pct = 0;
        float gpu_load = 0;
        float mem_pct = 0;
        float disk_pct = 0;
        float fps = 0;
        float cpu_temp = 0;
        float cpu_freq_mhz = 0;
        float gpu_temp = 0;
        float gpu_mem = 0;
        float gpu_freq_mhz = 0;
        float cpu_fan = 0;
        float gpu_fan = 0;
        float mem_used_gb = 0;
        float mem_total_gb = 0;
        float disk_used_gb = 0;
        float disk_total_gb = 0;
        float disk_free_gb = 0;
        float disk2_pct = 0;
        float disk2_used_gb = 0;
        float disk2_total_gb = 0;
        float net_sent = 0;
        float net_recv = 0;
        bool valid = false;
    };
    PcStats stats_;

    void CreateTheme1(lv_obj_t* parent);
    void CreateTheme2(lv_obj_t* parent);
    void CreateCard(CardId id, lv_obj_t* parent,
                    int cx, int cy, int arc_size,
                    const char* name, uint32_t color);
    void UpdateUI();
    void UpdateTheme1();
    void UpdateTheme2();
    void ParseStatsJson(const std::string& json);
    void ShowCurrentTheme();
    void LoadThemeFromNvs();
    void SaveThemeToNvs();

    static void PollTask(void* param);
    static void UITimerCallback(void* arg);
    static void OnSwipeEvent(lv_event_t* e);
};

#endif // _PC_INFO_DISPLAY_H_
