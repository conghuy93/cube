/*
 * PC Info Display — Dark dashboard for 240×240 ESP32 TFT
 *
 * Layout (matching reference PC monitoring watch-face):
 *   - "Live" + FPS indicator (top center)
 *   - CPU gauge (left) + GPU gauge (right) with temp/freq/VRAM
 *   - Clock (center, large, green)
 *   - RAM gauge (bottom-left) + SSD gauge (bottom-right) with sub-info
 *   - Network speed pill (bottom center)
 *   - "miniZ" label at very bottom
 *
 * Polls /screen/stats from MCP server every 2 seconds.
 */

#include "pc_info_display.h"

#include <cstring>
#include <cstdio>
#include <cmath>
#include <ctime>

#include <esp_log.h>
#include <esp_http_client.h>
#include <esp_lvgl_port.h>
#include <esp_heap_caps.h>
#include <cJSON.h>
#include <freertos/idf_additions.h>

static const char* TAG = "PcInfo";

#define POLL_INTERVAL_MS  1000      // poll every 1 s for near real-time
#define UI_UPDATE_MS      500000   // refresh UI every 500 ms
#define HTTP_TIMEOUT_MS   2000
#define POLL_TASK_STACK   (6 * 1024)

// ─── Color scheme (dark watch-face) ────────────────────────────
static constexpr uint32_t COL_BG       = 0x0C0C0E;  // near-black background
static constexpr uint32_t COL_TRACK    = 0x2A2A3A;  // dark arc track
static constexpr uint32_t COL_NORMAL   = 0x66FFCC;  // cyan-green (normal)
static constexpr uint32_t COL_WARN     = 0xFFB74D;  // orange (>70%)
static constexpr uint32_t COL_CRIT     = 0xFF6B6B;  // red (>85%)
static constexpr uint32_t COL_WHITE    = 0xFFFFFF;  // bright text
static constexpr uint32_t COL_DIM      = 0x888899;  // dim text
static constexpr uint32_t COL_GREEN    = 0x00FF88;  // clock / FPS green
static constexpr uint32_t COL_LIVE_RED = 0xFF6B6B;  // "Live" red
static constexpr uint32_t COL_CLOCK_BG = 0x1A1A2E;  // clock pill background

// ─── HTTP helper (same pattern as stream_minitv.cc) ────────────
static std::string http_get_string(const std::string& url, int timeout_ms = HTTP_TIMEOUT_MS)
{
    std::string result;

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = timeout_ms;
    config.buffer_size = 2048;
    config.buffer_size_tx = 512;
    config.skip_cert_common_name_check = true;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return result;

    esp_http_client_set_header(client, "User-Agent", "ESP32-PcInfo/1.0");

    if (esp_http_client_open(client, 0) != ESP_OK) {
        esp_http_client_cleanup(client);
        return result;
    }

    int content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return result;
    }

    char buf[512];
    int total = 0;
    while (true) {
        int read_len = esp_http_client_read(client, buf, sizeof(buf) - 1);
        if (read_len <= 0) break;
        result.append(buf, read_len);
        total += read_len;
        if (content_length > 0 && total >= content_length) break;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return result;
}

// ─── Static helper ─────────────────────────────────────────────

/*static*/ std::string PcInfoDisplay::FetchStatsJson(const std::string& server_url)
{
    return http_get_string(server_url + "/screen/stats");
}

// ─── Constructor / Destructor ──────────────────────────────────

PcInfoDisplay::PcInfoDisplay(int display_width, int display_height)
    : display_width_(display_width), display_height_(display_height)
{
}

PcInfoDisplay::~PcInfoDisplay()
{
    Stop();
    if (panel_) {
        lvgl_port_lock(0);
        lv_obj_del(panel_);
        lvgl_port_unlock();
        panel_ = nullptr;
    }
}

// ─── Create a gauge arc with name + value ──────────────────────

void PcInfoDisplay::CreateCard(CardId id, lv_obj_t* parent,
                                int cx, int cy, int arc_size,
                                const char* name, uint32_t color)
{
    card_colors_[id] = color;
    // Arc
    lv_obj_t* arc = lv_arc_create(parent);
    lv_obj_set_size(arc, arc_size, arc_size);
    lv_obj_align(arc, LV_ALIGN_CENTER, cx, cy);
    lv_arc_set_rotation(arc, 135);
    lv_arc_set_bg_angles(arc, 0, 270);
    lv_arc_set_range(arc, 0, 100);
    lv_arc_set_value(arc, 0);
    // Track
    lv_obj_set_style_arc_width(arc, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(COL_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_MAIN);
    // Indicator
    lv_obj_set_style_arc_width(arc, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    // No knob
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    card_arcs_[id] = arc;

    // Percentage value (inside arc, centered)
    lv_obj_t* val = lv_label_create(parent);
    lv_obj_set_style_text_font(val, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(val, lv_color_hex(COL_WHITE), 0);
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(val, "0%");
    lv_obj_align(val, LV_ALIGN_CENTER, cx, cy - 5);
    card_values_[id] = val;

    // Name label below percentage
    lv_obj_t* nm = lv_label_create(parent);
    lv_obj_set_style_text_font(nm, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(nm, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(nm, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(nm, name);
    lv_obj_align(nm, LV_ALIGN_CENTER, cx, cy + 12);
    card_names_[id] = nm;

    // Sub-info label 1 (above arc — temp or used)
    lv_obj_t* s1 = lv_label_create(parent);
    lv_obj_set_style_text_font(s1, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s1, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_align(s1, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s1, "--");
    lv_obj_align(s1, LV_ALIGN_CENTER, cx, cy - (arc_size / 2) - 8);
    card_sub1_[id] = s1;

    // Sub-info label 2 (below arc — freq or free)
    lv_obj_t* s2 = lv_label_create(parent);
    lv_obj_set_style_text_font(s2, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s2, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_align(s2, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s2, "--");
    lv_obj_align(s2, LV_ALIGN_CENTER, cx, cy + (arc_size / 2) + 8);
    card_sub2_[id] = s2;
}

// ─── Create all LVGL UI ────────────────────────────────────────

void PcInfoDisplay::Create()
{
    if (created_) return;

    lvgl_port_lock(0);
    auto screen = lv_screen_active();

    // Full-screen dark panel
    panel_ = lv_obj_create(screen);
    lv_obj_set_size(panel_, display_width_, display_height_);
    lv_obj_align(panel_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(panel_, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel_, 0, 0);
    lv_obj_set_style_radius(panel_, 0, 0);
    lv_obj_set_style_pad_all(panel_, 0, 0);
    lv_obj_set_scrollbar_mode(panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);

    // ── "Live" indicator (top-left, where clock used to be) ──
    live_dot_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(live_dot_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(live_dot_, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(live_dot_, "\xE2\x97\x8F");  // ● dot
    lv_obj_align(live_dot_, LV_ALIGN_TOP_LEFT, 2, 3);

    live_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(live_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(live_label_, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(live_label_, "Live");
    lv_obj_align(live_label_, LV_ALIGN_TOP_LEFT, 18, 3);

    // ── FPS label (center, between gauge rows) ──
    fps_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(fps_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(fps_label_, lv_color_hex(COL_GREEN), 0);
    lv_obj_set_style_text_align(fps_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(fps_label_, "0\nFPS");
    lv_obj_align(fps_label_, LV_ALIGN_CENTER, 0, 18);

    // ── CPU gauge (left, row 1) ── cyan
    CreateCard(CARD_CPU, panel_, -56, -32, 84, "CPU", 0x00DDFF);

    // ── GPU gauge (right, row 1) ── orange
    CreateCard(CARD_GPU, panel_, 56, -32, 84, "GPU", 0xFF9F43);

    // ── Clock (top center, large pill — moved from top-left) ──
    clock_bg_ = lv_obj_create(panel_);
    lv_obj_set_size(clock_bg_, 86, 28);
    lv_obj_align(clock_bg_, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_set_style_bg_color(clock_bg_, lv_color_hex(COL_CLOCK_BG), 0);
    lv_obj_set_style_bg_opa(clock_bg_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(clock_bg_, 8, 0);
    lv_obj_set_style_border_width(clock_bg_, 0, 0);
    lv_obj_set_style_pad_all(clock_bg_, 0, 0);
    lv_obj_set_scrollbar_mode(clock_bg_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(clock_bg_, LV_OBJ_FLAG_SCROLLABLE);

    clock_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(clock_label_, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(clock_label_, lv_color_hex(COL_GREEN), 0);
    lv_obj_set_style_text_align(clock_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(clock_label_, "00:00");
    lv_obj_align(clock_label_, LV_ALIGN_TOP_MID, 0, 5);

    // ── RAM gauge (left, row 2) ── green
    CreateCard(CARD_RAM, panel_, -56, 62, 84, "RAM", 0x2ED573);

    // ── SSD gauge (right, row 2) ── purple
    CreateCard(CARD_SSD, panel_, 56, 62, 84, "SSD", 0xA55EEA);

    // Hide sub1 (above arc) for bottom-row cards — overlaps with sub2 of top row
    lv_obj_add_flag(card_sub1_[CARD_RAM], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(card_sub1_[CARD_SSD], LV_OBJ_FLAG_HIDDEN);

    lvgl_port_unlock();
    created_ = true;

    ESP_LOGI(TAG, "PC Info display created (%dx%d)", display_width_, display_height_);
}

// ─── Show / Hide ───────────────────────────────────────────────

void PcInfoDisplay::Show(bool show)
{
    if (!panel_) return;
    if (show == visible_) return;

    lvgl_port_lock(0);
    if (show) {
        lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    }
    lvgl_port_unlock();
    visible_ = show;
}

// ─── JSON parsing ──────────────────────────────────────────────

void PcInfoDisplay::ParseStatsJson(const std::string& json)
{
    cJSON* root = cJSON_Parse(json.c_str());
    if (!root) {
        ESP_LOGW(TAG, "Failed to parse stats JSON");
        return;
    }

    auto get_f = [&](const char* key, float def) -> float {
        cJSON* item = cJSON_GetObjectItem(root, key);
        if (item && cJSON_IsNumber(item)) return (float)item->valuedouble;
        return def;
    };

    stats_.cpu_pct      = get_f("cpu_pct", 0);
    stats_.gpu_load     = get_f("gpu_load", 0);
    stats_.mem_pct      = get_f("mem_pct", 0);
    stats_.disk_pct     = get_f("disk_pct", 0);
    stats_.cpu_temp     = get_f("cpu_temp", 0);
    stats_.cpu_freq_mhz = get_f("cpu_freq_mhz", 0);
    stats_.gpu_temp     = get_f("gpu_temp", 0);
    stats_.gpu_mem      = get_f("gpu_mem_used", 0);  // server field: gpu_mem_used
    stats_.gpu_freq_mhz = get_f("gpu_freq_mhz", 0);
    stats_.mem_used_gb  = get_f("mem_used_gb", 0);
    stats_.mem_total_gb = get_f("mem_total_gb", 0);
    stats_.disk_free_gb = get_f("disk_free_gb", 0);
    stats_.net_sent     = get_f("net_sent", 0);
    stats_.net_recv     = get_f("net_recv", 0);

    // FPS from nested "stream" object
    cJSON* stream_obj = cJSON_GetObjectItem(root, "stream");
    if (stream_obj) {
        cJSON* fps_item = cJSON_GetObjectItem(stream_obj, "actual_fps");
        if (fps_item && cJSON_IsNumber(fps_item)) {
            stats_.fps = (float)fps_item->valuedouble;
        }
    }

    stats_.valid = true;
    cJSON_Delete(root);
}

// ─── Update LVGL UI from cached stats ──────────────────────────

void PcInfoDisplay::UpdateUI()
{
    if (!panel_ || !visible_) return;

    lvgl_port_lock(0);

    char buf[48];

    // Update clock
    time_t now = time(NULL);
    struct tm* tm_info = localtime(&now);
    if (tm_info) {
        snprintf(buf, sizeof(buf), "%02d:%02d", tm_info->tm_hour, tm_info->tm_min);
        lv_label_set_text(clock_label_, buf);
    }

    if (stats_.valid) {
        // ── CPU ──
        int cpu_val = (int)(stats_.cpu_pct + 0.5f);
        if (cpu_val > 100) cpu_val = 100;
        if (cpu_val < 0) cpu_val = 0;
        lv_arc_set_value(card_arcs_[CARD_CPU], cpu_val);
        lv_obj_set_style_arc_color(card_arcs_[CARD_CPU], lv_color_hex(card_colors_[CARD_CPU]), LV_PART_INDICATOR);
        snprintf(buf, sizeof(buf), "%d%%", cpu_val);
        lv_label_set_text(card_values_[CARD_CPU], buf);
        // CPU temp (sub1 — above arc)
        if (stats_.cpu_temp > 0) {
            snprintf(buf, sizeof(buf), "%.0f\xC2\xB0" "C", stats_.cpu_temp);
            lv_label_set_text(card_sub1_[CARD_CPU], buf);
        }
        // CPU freq (sub2 — below arc)
        if (stats_.cpu_freq_mhz > 0) {
            snprintf(buf, sizeof(buf), "%.0f MHz", stats_.cpu_freq_mhz);
            lv_label_set_text(card_sub2_[CARD_CPU], buf);
        }

        // ── GPU ──
        int gpu_val = (int)(stats_.gpu_load + 0.5f);
        if (gpu_val > 100) gpu_val = 100;
        if (gpu_val < 0) gpu_val = 0;
        lv_arc_set_value(card_arcs_[CARD_GPU], gpu_val);
        lv_obj_set_style_arc_color(card_arcs_[CARD_GPU], lv_color_hex(card_colors_[CARD_GPU]), LV_PART_INDICATOR);
        snprintf(buf, sizeof(buf), "%d%%", gpu_val);
        lv_label_set_text(card_values_[CARD_GPU], buf);
        // GPU temp (sub1)
        if (stats_.gpu_temp > 0) {
            snprintf(buf, sizeof(buf), "%.0f\xC2\xB0" "C", stats_.gpu_temp);
            lv_label_set_text(card_sub1_[CARD_GPU], buf);
        }
        // GPU VRAM (sub2)
        if (stats_.gpu_mem > 0) {
            snprintf(buf, sizeof(buf), "%.0fMB", stats_.gpu_mem);
            lv_label_set_text(card_sub2_[CARD_GPU], buf);
        }

        // ── RAM ──
        int ram_val = (int)(stats_.mem_pct + 0.5f);
        if (ram_val > 100) ram_val = 100;
        if (ram_val < 0) ram_val = 0;
        lv_arc_set_value(card_arcs_[CARD_RAM], ram_val);
        lv_obj_set_style_arc_color(card_arcs_[CARD_RAM], lv_color_hex(card_colors_[CARD_RAM]), LV_PART_INDICATOR);
        snprintf(buf, sizeof(buf), "%d%%", ram_val);
        lv_label_set_text(card_values_[CARD_RAM], buf);
        // RAM used/total (sub2 — below arc)
        snprintf(buf, sizeof(buf), "%.1f/%.1f GB", stats_.mem_used_gb, stats_.mem_total_gb);
        lv_label_set_text(card_sub2_[CARD_RAM], buf);

        // ── SSD ──
        int ssd_val = (int)(stats_.disk_pct + 0.5f);
        if (ssd_val > 100) ssd_val = 100;
        if (ssd_val < 0) ssd_val = 0;
        lv_arc_set_value(card_arcs_[CARD_SSD], ssd_val);
        lv_obj_set_style_arc_color(card_arcs_[CARD_SSD], lv_color_hex(card_colors_[CARD_SSD]), LV_PART_INDICATOR);
        snprintf(buf, sizeof(buf), "%d%%", ssd_val);
        lv_label_set_text(card_values_[CARD_SSD], buf);
        // SSD free (sub2 — below arc)
        snprintf(buf, sizeof(buf), "%.1f GB free", stats_.disk_free_gb);
        lv_label_set_text(card_sub2_[CARD_SSD], buf);

        // ── FPS ──
        int fps_val = (int)(stats_.fps + 0.5f);
        if (fps_val > 999) fps_val = 999;
        snprintf(buf, sizeof(buf), "%d\nFPS", fps_val);
        lv_label_set_text(fps_label_, buf);

        // ── Live indicator color — red when streaming, dim when idle ──
        uint32_t live_col = (stats_.fps > 0) ? COL_LIVE_RED : COL_DIM;
        lv_obj_set_style_text_color(live_dot_,   lv_color_hex(live_col), 0);
        lv_obj_set_style_text_color(live_label_, lv_color_hex(live_col), 0);

    }

    lvgl_port_unlock();
}

// ─── HTTP polling task ─────────────────────────────────────────

void PcInfoDisplay::PollTask(void* param)
{
    auto* self = static_cast<PcInfoDisplay*>(param);
    std::string url = self->server_url_ + "/screen/stats";

    ESP_LOGI(TAG, "Poll task started: %s", url.c_str());

    while (!self->stop_requested_) {
        std::string json = http_get_string(url);
        if (!json.empty()) {
            self->ParseStatsJson(json);
        } else {
            ESP_LOGW(TAG, "Failed to fetch stats");
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }

    ESP_LOGI(TAG, "Poll task stopped");
    self->poll_task_ = nullptr;
    vTaskDelete(nullptr);
}

// ─── UI timer callback ────────────────────────────────────────

void PcInfoDisplay::UITimerCallback(void* arg)
{
    auto* self = static_cast<PcInfoDisplay*>(arg);
    self->UpdateUI();
}

// ─── Start / Stop ──────────────────────────────────────────────

void PcInfoDisplay::Start()
{
    if (poll_task_) return;  // Already running

    stop_requested_ = false;

    // Start UI update timer
    if (!ui_timer_) {
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = UITimerCallback;
        timer_args.arg = this;
        timer_args.name = "pcinfo_ui";
        esp_timer_create(&timer_args, &ui_timer_);
    }
    esp_timer_start_periodic(ui_timer_, UI_UPDATE_MS);

    // Start HTTP poll task in PSRAM
    xTaskCreateWithCaps(PollTask, "pcinfo_poll", POLL_TASK_STACK,
                        this, 3, &poll_task_, MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "PC Info started");
}

void PcInfoDisplay::Stop()
{
    if (ui_timer_) {
        esp_timer_stop(ui_timer_);
    }

    if (poll_task_) {
        stop_requested_ = true;
        // Wait for task to exit (max 5s)
        for (int i = 0; i < 50 && poll_task_; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    ESP_LOGI(TAG, "PC Info stopped");
}
