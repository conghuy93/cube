#ifndef _PC_INFO_DISPLAY_H_
#define _PC_INFO_DISPLAY_H_

#include <string>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <lvgl.h>

/**
 * PC Info Display — Card-based dashboard for 240×240 TFT
 *
 * Shows CPU, GPU, RAM, SSD gauges with sub-info (temp/freq/VRAM/etc),
 * FPS, clock, network speed, LIVE indicator.
 * Polls /screen/stats JSON from the PC-side server.
 */
class PcInfoDisplay {
public:
    PcInfoDisplay(int display_width, int display_height);
    ~PcInfoDisplay();

    void SetServerUrl(const std::string& url) { server_url_ = url; }
    std::string GetServerUrl() const { return server_url_; }

    /** Fetch /screen/stats JSON from the given server URL synchronously. */
    static std::string FetchStatsJson(const std::string& server_url);

    void Create();
    void Show(bool show);
    bool IsVisible() const { return visible_; }
    void Start();
    void Stop();

private:
    int display_width_;
    int display_height_;
    std::string server_url_ = "http://192.168.0.216:8001";
    bool visible_ = false;
    bool created_ = false;

    lv_obj_t* panel_ = nullptr;

    // 4 gauge cards: CPU, GPU, RAM, SSD
    static constexpr int CARD_COUNT = 4;
    enum CardId { CARD_CPU = 0, CARD_GPU, CARD_RAM, CARD_SSD };

    lv_obj_t* cards_[CARD_COUNT] = {};
    lv_obj_t* card_arcs_[CARD_COUNT] = {};
    lv_obj_t* card_values_[CARD_COUNT] = {};    // "40%"
    lv_obj_t* card_names_[CARD_COUNT] = {};     // "CPU"
    lv_obj_t* card_sub1_[CARD_COUNT] = {};      // sub-info line 1 (temp / used)
    lv_obj_t* card_sub2_[CARD_COUNT] = {};      // sub-info line 2 (freq / free)

    // Header
    lv_obj_t* live_dot_ = nullptr;
    lv_obj_t* live_label_ = nullptr;
    lv_obj_t* fps_label_ = nullptr;

    // Clock
    lv_obj_t* clock_bg_ = nullptr;
    lv_obj_t* clock_label_ = nullptr;

    // HTTP polling task
    TaskHandle_t poll_task_ = nullptr;
    volatile bool stop_requested_ = false;

    // UI update timer
    esp_timer_handle_t ui_timer_ = nullptr;

    // Cached stats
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
        float mem_used_gb = 0;
        float mem_total_gb = 0;
        float disk_free_gb = 0;
        float net_sent = 0;
        float net_recv = 0;
        bool valid = false;
    };
    PcStats stats_;

    void CreateCard(CardId id, lv_obj_t* parent,
                    int cx, int cy, int arc_size,
                    const char* name, uint32_t color);
    uint32_t card_colors_[CARD_COUNT] = {};
    void UpdateUI();
    void ParseStatsJson(const std::string& json);

    static void PollTask(void* param);
    static void UITimerCallback(void* arg);
};

#endif // _PC_INFO_DISPLAY_H_
