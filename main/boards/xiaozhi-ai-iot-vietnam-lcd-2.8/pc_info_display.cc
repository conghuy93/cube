/*
 * PC Info Display — Multi-theme dashboard for 240×320 ESP32 TFT
 *
 * Theme 1 "Gauge": 4 arc gauges (CPU/GPU/RAM/SSD) + clock + FPS
 * Theme 2 "Card":  Modern card layout matching desktop monitoring app
 *                  (CPU/GPU cards with arc + bars, RAM, Network, Storage)
 *
 * Tap anywhere to cycle themes. Selection persisted in NVS.
 * Polls /screen/stats from MCP server every 2 seconds.
 */

#include "pc_info_display.h"

#include <cstring>
#include <cstdio>
#include <cmath>
#include <ctime>
#include <algorithm>

#include <esp_log.h>
#include <esp_http_client.h>
#include <esp_lvgl_port.h>
#include <esp_heap_caps.h>
#include <cJSON.h>
#include <freertos/idf_additions.h>
#include <nvs_flash.h>
#include <nvs.h>

static const char* TAG = "PcInfo";

#define POLL_INTERVAL_MS  2000
#define UI_UPDATE_MS      1000000  // 1s in µs
#define HTTP_TIMEOUT_MS   3000
#define POLL_TASK_STACK   (6 * 1024)

// ─── Theme 1 colors (dark watch-face) ──────────────────────────
static constexpr uint32_t COL_BG       = 0x0C0C0E;
static constexpr uint32_t COL_TRACK    = 0x2A2A3A;
static constexpr uint32_t COL_WHITE    = 0xFFFFFF;
static constexpr uint32_t COL_DIM      = 0x888899;
static constexpr uint32_t COL_GREEN    = 0x00FF88;
static constexpr uint32_t COL_LIVE_RED = 0xFF6B6B;
static constexpr uint32_t COL_CLOCK_BG = 0x1A1A2E;

// ─── Theme 2 colors (modern card dashboard) ────────────────────
static constexpr uint32_t T2_BG       = 0xECEDF3;
static constexpr uint32_t T2_CARD_BG  = 0xFFFFFF;
static constexpr uint32_t T2_TEXT     = 0x2C2C3A;
static constexpr uint32_t T2_DIM      = 0x8888AA;
static constexpr uint32_t T2_ARC_BG   = 0xE0E0E8;
static constexpr uint32_t T2_ACCENT   = 0x3B3B5C;
static constexpr uint32_t T2_BAR_BG   = 0xD0D0D8;
static constexpr uint32_t T2_BAR_C    = 0x3B3B5C;
static constexpr uint32_t T2_BAR_F    = 0x2A2A44;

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

// ─── Constructor / Destructor ──────────────────────────────────

PcInfoDisplay::PcInfoDisplay(int display_width, int display_height)
    : display_width_(display_width), display_height_(display_height)
{
    LoadThemeFromNvs();
}

// ─── NVS theme persistence ────────────────────────────────────

void PcInfoDisplay::LoadThemeFromNvs()
{
    nvs_handle_t nvs;
    if (nvs_open("pcinfo", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t val = 0;
        if (nvs_get_u8(nvs, "theme", &val) == ESP_OK && val < THEME_COUNT) {
            current_theme_ = (Theme)val;
        }
        nvs_close(nvs);
    }
}

void PcInfoDisplay::SaveThemeToNvs()
{
    nvs_handle_t nvs;
    if (nvs_open("pcinfo", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "theme", (uint8_t)current_theme_);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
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

// ─── Create a gauge arc with name + value (Theme 1) ────────────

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

// ─── Theme 1: Gauge layout ────────────────────────────────────

void PcInfoDisplay::CreateTheme1(lv_obj_t* parent)
{
    t1_panel_ = lv_obj_create(parent);
    lv_obj_set_size(t1_panel_, display_width_, display_height_);
    lv_obj_align(t1_panel_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(t1_panel_, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(t1_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(t1_panel_, 0, 0);
    lv_obj_set_style_radius(t1_panel_, 0, 0);
    lv_obj_set_style_pad_all(t1_panel_, 0, 0);
    lv_obj_set_scrollbar_mode(t1_panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(t1_panel_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(t1_panel_, LV_OBJ_FLAG_GESTURE_BUBBLE);

    // "Live" indicator
    live_dot_ = lv_label_create(t1_panel_);
    lv_obj_set_style_text_font(live_dot_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(live_dot_, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(live_dot_, "\xE2\x97\x8F");
    lv_obj_align(live_dot_, LV_ALIGN_TOP_LEFT, 2, 3);

    live_label_ = lv_label_create(t1_panel_);
    lv_obj_set_style_text_font(live_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(live_label_, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(live_label_, "Live");
    lv_obj_align(live_label_, LV_ALIGN_TOP_LEFT, 18, 3);

    // FPS
    fps_label_ = lv_label_create(t1_panel_);
    lv_obj_set_style_text_font(fps_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(fps_label_, lv_color_hex(COL_GREEN), 0);
    lv_obj_set_style_text_align(fps_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(fps_label_, "0\nFPS");
    lv_obj_align(fps_label_, LV_ALIGN_CENTER, 0, 18);

    // CPU (left, row 1)
    CreateCard(CARD_CPU, t1_panel_, -56, -32, 84, "CPU", 0x00DDFF);
    // GPU (right, row 1)
    CreateCard(CARD_GPU, t1_panel_, 56, -32, 84, "GPU", 0xFF9F43);

    // Clock pill
    clock_bg_ = lv_obj_create(t1_panel_);
    lv_obj_set_size(clock_bg_, 86, 28);
    lv_obj_align(clock_bg_, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_set_style_bg_color(clock_bg_, lv_color_hex(COL_CLOCK_BG), 0);
    lv_obj_set_style_bg_opa(clock_bg_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(clock_bg_, 8, 0);
    lv_obj_set_style_border_width(clock_bg_, 0, 0);
    lv_obj_set_style_pad_all(clock_bg_, 0, 0);
    lv_obj_set_scrollbar_mode(clock_bg_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(clock_bg_, LV_OBJ_FLAG_SCROLLABLE);

    clock_label_ = lv_label_create(t1_panel_);
    lv_obj_set_style_text_font(clock_label_, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(clock_label_, lv_color_hex(COL_GREEN), 0);
    lv_obj_set_style_text_align(clock_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(clock_label_, "00:00");
    lv_obj_align(clock_label_, LV_ALIGN_TOP_MID, 0, 5);

    // RAM (left, row 2)
    CreateCard(CARD_RAM, t1_panel_, -56, 62, 84, "RAM", 0x2ED573);
    // SSD (right, row 2)
    CreateCard(CARD_SSD, t1_panel_, 56, 62, 84, "SSD", 0xA55EEA);

    lv_obj_add_flag(card_sub1_[CARD_RAM], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(card_sub1_[CARD_SSD], LV_OBJ_FLAG_HIDDEN);
}

// ─── Theme 2 LVGL helpers ─────────────────────────────────────

static lv_obj_t* make_card(lv_obj_t* parent, int x, int y, int w, int h)
{
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_bg_color(card, lv_color_hex(T2_CARD_BG), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 10, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 4, 0);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    return card;
}

static lv_obj_t* make_small_arc(lv_obj_t* parent, int cx, int cy, int size, uint32_t color)
{
    lv_obj_t* arc = lv_arc_create(parent);
    lv_obj_set_size(arc, size, size);
    lv_obj_align(arc, LV_ALIGN_TOP_LEFT, cx, cy);
    lv_arc_set_rotation(arc, 135);
    lv_arc_set_bg_angles(arc, 0, 270);
    lv_arc_set_range(arc, 0, 100);
    lv_arc_set_value(arc, 0);
    lv_obj_set_style_arc_width(arc, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(T2_ARC_BG), LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    return arc;
}

static lv_obj_t* make_label(lv_obj_t* parent, const lv_font_t* font,
                             uint32_t color, const char* text,
                             lv_align_t align, int x, int y)
{
    lv_obj_t* lb = lv_label_create(parent);
    lv_obj_set_style_text_font(lb, font, 0);
    lv_obj_set_style_text_color(lb, lv_color_hex(color), 0);
    lv_label_set_text(lb, text);
    lv_obj_align(lb, align, x, y);
    return lb;
}

static lv_obj_t* make_bar(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t* bar = lv_bar_create(parent);
    lv_obj_set_pos(bar, x, y);
    lv_obj_set_size(bar, w, h);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, lv_color_hex(T2_BAR_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 4, LV_PART_INDICATOR);
    return bar;
}

// ─── Theme 2: Card layout ─────────────────────────────────────

void PcInfoDisplay::CreateTheme2(lv_obj_t* parent)
{
    t2_panel_ = lv_obj_create(parent);
    lv_obj_set_size(t2_panel_, display_width_, display_height_);
    lv_obj_align(t2_panel_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(t2_panel_, lv_color_hex(T2_BG), 0);
    lv_obj_set_style_bg_opa(t2_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(t2_panel_, 0, 0);
    lv_obj_set_style_radius(t2_panel_, 0, 0);
    lv_obj_set_style_pad_all(t2_panel_, 0, 0);
    lv_obj_set_scrollbar_mode(t2_panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(t2_panel_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(t2_panel_, LV_OBJ_FLAG_GESTURE_BUBBLE);

    // Layout: 240×320
    // Row 1 (y=4):   CPU (114×96) | GPU (114×96)
    // Row 2 (y=104): RAM (114×72) | Network (114×72)
    // Row 3 (y=180): Storage (232×64)
    int cw = (display_width_ - 12) / 2;
    int pad = 4;

    // ── CPU card ──
    {
        lv_obj_t* card = make_card(t2_panel_, pad, pad, cw, 96);
        make_label(card, &lv_font_montserrat_14, T2_TEXT, "CPU",
                   LV_ALIGN_TOP_LEFT, 4, 2);
        t2_cpu_arc_ = make_small_arc(card, 4, 18, 52, T2_ACCENT);
        t2_cpu_pct_ = lv_label_create(card);
        lv_obj_set_style_text_font(t2_cpu_pct_, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(t2_cpu_pct_, lv_color_hex(T2_TEXT), 0);
        lv_label_set_text(t2_cpu_pct_, "0%");
        lv_obj_align_to(t2_cpu_pct_, t2_cpu_arc_, LV_ALIGN_CENTER, 0, 0);
        t2_cpu_load_label_ = make_label(card, &lv_font_montserrat_14, T2_DIM, "Load",
                                         LV_ALIGN_TOP_LEFT, 16, 72);
        t2_cpu_temp_  = make_label(card, &lv_font_montserrat_14, T2_DIM, "Temp  --",
                                    LV_ALIGN_TOP_LEFT, 58, 20);
        t2_cpu_clock_ = make_label(card, &lv_font_montserrat_14, T2_DIM, "Clock --",
                                    LV_ALIGN_TOP_LEFT, 58, 38);
        t2_cpu_fan_   = make_label(card, &lv_font_montserrat_14, T2_DIM, "Fan   --",
                                    LV_ALIGN_TOP_LEFT, 58, 56);
    }

    // ── GPU card ──
    {
        lv_obj_t* card = make_card(t2_panel_, pad + cw + pad, pad, cw, 96);
        make_label(card, &lv_font_montserrat_14, T2_TEXT, "GPU",
                   LV_ALIGN_TOP_LEFT, 4, 2);
        t2_gpu_arc_ = make_small_arc(card, 4, 18, 52, T2_ACCENT);
        t2_gpu_pct_ = lv_label_create(card);
        lv_obj_set_style_text_font(t2_gpu_pct_, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(t2_gpu_pct_, lv_color_hex(T2_TEXT), 0);
        lv_label_set_text(t2_gpu_pct_, "0%");
        lv_obj_align_to(t2_gpu_pct_, t2_gpu_arc_, LV_ALIGN_CENTER, 0, 0);
        t2_gpu_load_label_ = make_label(card, &lv_font_montserrat_14, T2_DIM, "Load",
                                         LV_ALIGN_TOP_LEFT, 16, 72);
        t2_gpu_temp_  = make_label(card, &lv_font_montserrat_14, T2_DIM, "Temp  --",
                                    LV_ALIGN_TOP_LEFT, 58, 20);
        t2_gpu_clock_ = make_label(card, &lv_font_montserrat_14, T2_DIM, "Clock --",
                                    LV_ALIGN_TOP_LEFT, 58, 38);
        t2_gpu_fan_   = make_label(card, &lv_font_montserrat_14, T2_DIM, "Fan   --",
                                    LV_ALIGN_TOP_LEFT, 58, 56);
    }

    // ── RAM card ──
    {
        lv_obj_t* card = make_card(t2_panel_, pad, 96 + pad * 2, cw, 72);
        make_label(card, &lv_font_montserrat_14, T2_TEXT, "RAM",
                   LV_ALIGN_TOP_LEFT, 4, 2);
        t2_ram_arc_ = make_small_arc(card, 4, 18, 40, T2_ACCENT);
        t2_ram_pct_ = lv_label_create(card);
        lv_obj_set_style_text_font(t2_ram_pct_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(t2_ram_pct_, lv_color_hex(T2_TEXT), 0);
        lv_label_set_text(t2_ram_pct_, "0%");
        lv_obj_align_to(t2_ram_pct_, t2_ram_arc_, LV_ALIGN_CENTER, 0, 0);
        t2_ram_load_label_ = make_label(card, &lv_font_montserrat_14, T2_DIM, "Load",
                                         LV_ALIGN_TOP_LEFT, 10, 58);
        t2_ram_info_ = make_label(card, &lv_font_montserrat_14, T2_DIM, "-- / -- GB",
                                   LV_ALIGN_TOP_LEFT, 48, 28);
    }

    // ── Network card ──
    {
        lv_obj_t* card = make_card(t2_panel_, pad + cw + pad, 96 + pad * 2, cw, 72);
        make_label(card, &lv_font_montserrat_14, T2_TEXT, "Network",
                   LV_ALIGN_TOP_LEFT, 4, 2);
        make_label(card, &lv_font_montserrat_14, T2_DIM, LV_SYMBOL_UP,
                   LV_ALIGN_TOP_RIGHT, -4, 22);
        t2_net_up_ = make_label(card, &lv_font_montserrat_16, T2_ACCENT, "0KB/s",
                                 LV_ALIGN_TOP_LEFT, 8, 20);
        make_label(card, &lv_font_montserrat_14, T2_DIM, LV_SYMBOL_DOWN,
                   LV_ALIGN_TOP_RIGHT, -4, 44);
        t2_net_down_ = make_label(card, &lv_font_montserrat_16, T2_ACCENT, "0KB/s",
                                   LV_ALIGN_TOP_LEFT, 8, 42);
    }

    // ── Storage card ──
    {
        int stor_w = display_width_ - pad * 2;
        lv_obj_t* card = make_card(t2_panel_, pad, 96 + 72 + pad * 3, stor_w, 64);
        make_label(card, &lv_font_montserrat_14, T2_TEXT, "Storage",
                   LV_ALIGN_TOP_LEFT, 4, 0);
        make_label(card, &lv_font_montserrat_14, T2_DIM, "C:\\",
                   LV_ALIGN_TOP_LEFT, 4, 18);
        t2_stor_bar1_ = make_bar(card, 30, 20, stor_w - 44, 14, T2_BAR_C);
        t2_stor_label1_ = make_label(card, &lv_font_montserrat_14, COL_WHITE, "",
                                      LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_align_to(t2_stor_label1_, t2_stor_bar1_, LV_ALIGN_CENTER, 0, 0);

        make_label(card, &lv_font_montserrat_14, T2_DIM, "F:\\",
                   LV_ALIGN_TOP_LEFT, 4, 38);
        t2_stor_bar2_ = make_bar(card, 30, 40, stor_w - 44, 14, T2_BAR_F);
        t2_stor_label2_ = make_label(card, &lv_font_montserrat_14, COL_WHITE, "",
                                      LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_align_to(t2_stor_label2_, t2_stor_bar2_, LV_ALIGN_CENTER, 0, 0);
    }
}

// ─── Create all LVGL UI ────────────────────────────────────────

void PcInfoDisplay::Create()
{
    if (created_) return;

    lvgl_port_lock(0);
    auto screen = lv_screen_active();

    // Root panel — handles tap events
    panel_ = lv_obj_create(screen);
    lv_obj_set_size(panel_, display_width_, display_height_);
    lv_obj_align(panel_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(panel_, 0, 0);
    lv_obj_set_style_radius(panel_, 0, 0);
    lv_obj_set_style_pad_all(panel_, 0, 0);
    lv_obj_set_scrollbar_mode(panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);

    CreateTheme1(panel_);
    CreateTheme2(panel_);
    ShowCurrentTheme();

    // Transparent swipe overlay — topmost child, catches swipe left/right
    lv_obj_t* ov = lv_obj_create(panel_);
    lv_obj_set_size(ov, display_width_, display_height_);
    lv_obj_align(ov, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ov, 0, 0);
    lv_obj_set_style_radius(ov, 0, 0);
    lv_obj_set_style_pad_all(ov, 0, 0);
    lv_obj_set_scrollbar_mode(ov, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ov, OnSwipeEvent, LV_EVENT_PRESSED,   this);
    lv_obj_add_event_cb(ov, OnSwipeEvent, LV_EVENT_PRESSING,  this);
    lv_obj_add_event_cb(ov, OnSwipeEvent, LV_EVENT_RELEASED,  this);

    lvgl_port_unlock();
    created_ = true;

    ESP_LOGI(TAG, "PC Info display created (%dx%d), theme=%d",
             display_width_, display_height_, current_theme_);
}

// ─── Show / hide theme panels ──────────────────────────────────

void PcInfoDisplay::ShowCurrentTheme()
{
    if (t1_panel_) {
        if (current_theme_ == THEME_GAUGE)
            lv_obj_remove_flag(t1_panel_, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(t1_panel_, LV_OBJ_FLAG_HIDDEN);
    }
    if (t2_panel_) {
        if (current_theme_ == THEME_CARD)
            lv_obj_remove_flag(t2_panel_, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(t2_panel_, LV_OBJ_FLAG_HIDDEN);
    }
}

// ─── Show / Hide ───────────────────────────────────────────────

void PcInfoDisplay::Show(bool show)
{
    if (!panel_) return;
    if (show == visible_) return;

    lvgl_port_lock(0);
    if (show) {
        lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(panel_);
    } else {
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    }
    lvgl_port_unlock();
    visible_ = show;
}

// ─── Swipe left/right to cycle themes ────────────────────────

void PcInfoDisplay::OnSwipeEvent(lv_event_t* e)
{
    auto* self = static_cast<PcInfoDisplay*>(lv_event_get_user_data(e));
    lv_event_code_t code = lv_event_get_code(e);

    lv_indev_t* indev = lv_indev_get_act();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        self->swipe_start_x_ = pt.x;
        self->swipe_last_x_  = pt.x;
    } else if (code == LV_EVENT_PRESSING) {
        self->swipe_last_x_ = pt.x;
    } else if (code == LV_EVENT_RELEASED) {
        // Use swipe_last_x_ because indev point on RELEASED may be (0,0)
        lv_coord_t dx = self->swipe_last_x_ - self->swipe_start_x_;
        if (dx > 40 || dx < -40) {  // 40px threshold
            self->CycleTheme();
        }
    }
}

void PcInfoDisplay::CycleTheme()
{
    current_theme_ = (Theme)((current_theme_ + 1) % THEME_COUNT);
    ESP_LOGI(TAG, "Theme switched to %d", current_theme_);

    lvgl_port_lock(0);
    ShowCurrentTheme();
    lvgl_port_unlock();

    SaveThemeToNvs();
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

    stats_.cpu_pct       = get_f("cpu_pct", 0);
    stats_.gpu_load      = get_f("gpu_load", 0);
    stats_.mem_pct       = get_f("mem_pct", 0);
    stats_.disk_pct      = get_f("disk_pct", 0);
    stats_.cpu_temp      = get_f("cpu_temp", 0);
    stats_.cpu_freq_mhz  = get_f("cpu_freq_mhz", 0);
    stats_.gpu_temp      = get_f("gpu_temp", 0);
    // gpu_mem: new server sends gpu_mem_used + gpu_mem_total (ints); old server sends "2927/12282MB" string
    {
        cJSON* gmu = cJSON_GetObjectItem(root, "gpu_mem_used");
        cJSON* gmt = cJSON_GetObjectItem(root, "gpu_mem_total");
        if (gmu && cJSON_IsNumber(gmu)) {
            stats_.gpu_mem = (float)gmu->valuedouble;
        } else {
            // old format: string "2927/12282MB"
            cJSON* gm = cJSON_GetObjectItem(root, "gpu_mem");
            if (gm && cJSON_IsString(gm)) {
                float used = 0;
                sscanf(gm->valuestring, "%f", &used);
                stats_.gpu_mem = used;
            } else if (gm && cJSON_IsNumber(gm)) {
                stats_.gpu_mem = (float)gm->valuedouble;
            } else {
                stats_.gpu_mem = 0;
            }
        }
        (void)gmt; // may use for total in future
    }
    stats_.gpu_freq_mhz  = get_f("gpu_freq_mhz", 0);
    stats_.cpu_fan       = get_f("cpu_fan", 0);
    stats_.gpu_fan       = get_f("gpu_fan", 0);
    stats_.mem_used_gb   = get_f("mem_used_gb", 0);
    stats_.mem_total_gb  = get_f("mem_total_gb", 0);
    stats_.disk_used_gb  = get_f("disk_used_gb", 0);
    stats_.disk_total_gb = get_f("disk_total_gb", 0);
    stats_.disk_free_gb  = get_f("disk_free_gb", 0);
    // disk_used_gb may be absent: compute from total - free
    if (stats_.disk_used_gb == 0 && stats_.disk_total_gb > 0)
        stats_.disk_used_gb = stats_.disk_total_gb - stats_.disk_free_gb;
    stats_.disk2_pct     = get_f("disk2_pct", 0);
    stats_.disk2_used_gb = get_f("disk2_used_gb", 0);
    stats_.disk2_total_gb= get_f("disk2_total_gb", 0);

    // net_sent/net_recv: server sends cumulative bytes since boot.
    // Compute per-second speed as delta / poll interval.
    {
        auto get_d = [&](const char* key) -> double {
            cJSON* item = cJSON_GetObjectItem(root, key);
            if (item && cJSON_IsNumber(item)) return item->valuedouble;
            return -1.0;
        };
        double cur_sent = get_d("net_sent");
        double cur_recv = get_d("net_recv");
        constexpr float interval_s = POLL_INTERVAL_MS / 1000.0f;
        if (prev_net_sent_raw_ >= 0 && cur_sent >= prev_net_sent_raw_)
            stats_.net_sent = (float)((cur_sent - prev_net_sent_raw_) / interval_s);
        if (prev_net_recv_raw_ >= 0 && cur_recv >= prev_net_recv_raw_)
            stats_.net_recv = (float)((cur_recv - prev_net_recv_raw_) / interval_s);
        if (cur_sent >= 0) prev_net_sent_raw_ = cur_sent;
        if (cur_recv >= 0) prev_net_recv_raw_ = cur_recv;
    }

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

// ─── Update Theme 1 UI ────────────────────────────────────────

void PcInfoDisplay::UpdateTheme1()
{
    char buf[48];

    // Clock
    time_t now = time(NULL);
    struct tm* tm_info = localtime(&now);
    if (tm_info) {
        snprintf(buf, sizeof(buf), "%02d:%02d", tm_info->tm_hour, tm_info->tm_min);
        lv_label_set_text(clock_label_, buf);
    }

    if (!stats_.valid) return;

    // CPU
    int cpu_val = std::min(100, std::max(0, (int)(stats_.cpu_pct + 0.5f)));
    lv_arc_set_value(card_arcs_[CARD_CPU], cpu_val);
    snprintf(buf, sizeof(buf), "%d%%", cpu_val);
    lv_label_set_text(card_values_[CARD_CPU], buf);
    if (stats_.cpu_temp > 0) {
        snprintf(buf, sizeof(buf), "%.0f\xC2\xB0" "C", stats_.cpu_temp);
        lv_label_set_text(card_sub1_[CARD_CPU], buf);
    }
    if (stats_.cpu_freq_mhz > 0) {
        snprintf(buf, sizeof(buf), "%.0f MHz", stats_.cpu_freq_mhz);
        lv_label_set_text(card_sub2_[CARD_CPU], buf);
    }

    // GPU
    int gpu_val = std::min(100, std::max(0, (int)(stats_.gpu_load + 0.5f)));
    lv_arc_set_value(card_arcs_[CARD_GPU], gpu_val);
    snprintf(buf, sizeof(buf), "%d%%", gpu_val);
    lv_label_set_text(card_values_[CARD_GPU], buf);
    if (stats_.gpu_temp > 0) {
        snprintf(buf, sizeof(buf), "%.0f\xC2\xB0" "C", stats_.gpu_temp);
        lv_label_set_text(card_sub1_[CARD_GPU], buf);
    }
    if (stats_.gpu_mem > 0) {
        snprintf(buf, sizeof(buf), "%.0fMB", stats_.gpu_mem);
        lv_label_set_text(card_sub2_[CARD_GPU], buf);
    }

    // RAM
    int ram_val = std::min(100, std::max(0, (int)(stats_.mem_pct + 0.5f)));
    lv_arc_set_value(card_arcs_[CARD_RAM], ram_val);
    snprintf(buf, sizeof(buf), "%d%%", ram_val);
    lv_label_set_text(card_values_[CARD_RAM], buf);
    snprintf(buf, sizeof(buf), "%.1f/%.1f GB", stats_.mem_used_gb, stats_.mem_total_gb);
    lv_label_set_text(card_sub2_[CARD_RAM], buf);

    // SSD
    int ssd_val = std::min(100, std::max(0, (int)(stats_.disk_pct + 0.5f)));
    lv_arc_set_value(card_arcs_[CARD_SSD], ssd_val);
    snprintf(buf, sizeof(buf), "%d%%", ssd_val);
    lv_label_set_text(card_values_[CARD_SSD], buf);
    snprintf(buf, sizeof(buf), "%.1f GB free", stats_.disk_free_gb);
    lv_label_set_text(card_sub2_[CARD_SSD], buf);

    // FPS
    int fps_val = std::min(999, (int)(stats_.fps + 0.5f));
    snprintf(buf, sizeof(buf), "%d\nFPS", fps_val);
    lv_label_set_text(fps_label_, buf);

    // Live indicator
    uint32_t live_col = (stats_.fps > 0) ? COL_LIVE_RED : COL_DIM;
    lv_obj_set_style_text_color(live_dot_,   lv_color_hex(live_col), 0);
    lv_obj_set_style_text_color(live_label_, lv_color_hex(live_col), 0);
}

// ─── Update Theme 2 UI ────────────────────────────────────────

static void format_speed(char* buf, int buflen, float bytes_per_sec)
{
    if (bytes_per_sec >= 1024 * 1024)
        snprintf(buf, buflen, "%.1fMB/s", bytes_per_sec / (1024 * 1024));
    else if (bytes_per_sec >= 1024)
        snprintf(buf, buflen, "%.0fKB/s", bytes_per_sec / 1024);
    else
        snprintf(buf, buflen, "%.0fB/s", bytes_per_sec);
}

void PcInfoDisplay::UpdateTheme2()
{
    if (!stats_.valid) return;

    char buf[48];

    // CPU
    int cpu_val = std::min(100, std::max(0, (int)(stats_.cpu_pct + 0.5f)));
    lv_arc_set_value(t2_cpu_arc_, cpu_val);
    snprintf(buf, sizeof(buf), "%d%%", cpu_val);
    lv_label_set_text(t2_cpu_pct_, buf);
    lv_obj_align_to(t2_cpu_pct_, t2_cpu_arc_, LV_ALIGN_CENTER, 0, 0);

    if (stats_.cpu_temp > 0) {
        snprintf(buf, sizeof(buf), "%.0f\xC2\xB0" "C", stats_.cpu_temp);
        lv_label_set_text(t2_cpu_temp_, buf);
    }
    if (stats_.cpu_freq_mhz > 0) {
        if (stats_.cpu_freq_mhz >= 1000)
            snprintf(buf, sizeof(buf), "%.1fGHz", stats_.cpu_freq_mhz / 1000.0f);
        else
            snprintf(buf, sizeof(buf), "%.0fMHz", stats_.cpu_freq_mhz);
        lv_label_set_text(t2_cpu_clock_, buf);
    }
    if (stats_.cpu_fan > 0)
        snprintf(buf, sizeof(buf), "%.0fRPM", stats_.cpu_fan);
    else
        snprintf(buf, sizeof(buf), "--RPM");
    lv_label_set_text(t2_cpu_fan_, buf);

    snprintf(buf, sizeof(buf), "%s", (cpu_val > 85) ? "High" :
             (cpu_val > 50) ? "Medium" : "Low");
    lv_label_set_text(t2_cpu_load_label_, buf);

    // GPU
    int gpu_val = std::min(100, std::max(0, (int)(stats_.gpu_load + 0.5f)));
    lv_arc_set_value(t2_gpu_arc_, gpu_val);
    snprintf(buf, sizeof(buf), "%d%%", gpu_val);
    lv_label_set_text(t2_gpu_pct_, buf);
    lv_obj_align_to(t2_gpu_pct_, t2_gpu_arc_, LV_ALIGN_CENTER, 0, 0);

    if (stats_.gpu_temp > 0) {
        snprintf(buf, sizeof(buf), "%.0f\xC2\xB0" "C", stats_.gpu_temp);
        lv_label_set_text(t2_gpu_temp_, buf);
    }
    if (stats_.gpu_freq_mhz > 0) {
        if (stats_.gpu_freq_mhz >= 1000)
            snprintf(buf, sizeof(buf), "%.1fGHz", stats_.gpu_freq_mhz / 1000.0f);
        else
            snprintf(buf, sizeof(buf), "%.0fMHz", stats_.gpu_freq_mhz);
        lv_label_set_text(t2_gpu_clock_, buf);
    }
    if (stats_.gpu_fan > 0)
        snprintf(buf, sizeof(buf), "%.0fRPM", stats_.gpu_fan);
    else
        snprintf(buf, sizeof(buf), "0RPM");
    lv_label_set_text(t2_gpu_fan_, buf);

    snprintf(buf, sizeof(buf), "%s", (gpu_val > 85) ? "High" :
             (gpu_val > 50) ? "Medium" : "Low");
    lv_label_set_text(t2_gpu_load_label_, buf);

    // RAM
    int ram_val = std::min(100, std::max(0, (int)(stats_.mem_pct + 0.5f)));
    lv_arc_set_value(t2_ram_arc_, ram_val);
    snprintf(buf, sizeof(buf), "%d%%", ram_val);
    lv_label_set_text(t2_ram_pct_, buf);
    lv_obj_align_to(t2_ram_pct_, t2_ram_arc_, LV_ALIGN_CENTER, 0, 0);

    snprintf(buf, sizeof(buf), "%.1f/%.1fGB", stats_.mem_used_gb, stats_.mem_total_gb);
    lv_label_set_text(t2_ram_info_, buf);

    snprintf(buf, sizeof(buf), "%s", (ram_val > 85) ? "High" : "Load");
    lv_label_set_text(t2_ram_load_label_, buf);

    // Network
    format_speed(buf, sizeof(buf), stats_.net_sent);
    lv_label_set_text(t2_net_up_, buf);
    format_speed(buf, sizeof(buf), stats_.net_recv);
    lv_label_set_text(t2_net_down_, buf);

    // Storage
    int disk1_pct = std::min(100, std::max(0, (int)(stats_.disk_pct + 0.5f)));
    lv_bar_set_value(t2_stor_bar1_, disk1_pct, LV_ANIM_OFF);
    if (stats_.disk_total_gb > 0)
        snprintf(buf, sizeof(buf), "%.0f/%.0fGB", stats_.disk_used_gb, stats_.disk_total_gb);
    else
        snprintf(buf, sizeof(buf), "%d%%", disk1_pct);
    lv_label_set_text(t2_stor_label1_, buf);
    lv_obj_align_to(t2_stor_label1_, t2_stor_bar1_, LV_ALIGN_CENTER, 0, 0);

    int disk2_pct = std::min(100, std::max(0, (int)(stats_.disk2_pct + 0.5f)));
    lv_bar_set_value(t2_stor_bar2_, disk2_pct, LV_ANIM_OFF);
    if (stats_.disk2_total_gb > 0)
        snprintf(buf, sizeof(buf), "%.0f/%.0fGB", stats_.disk2_used_gb, stats_.disk2_total_gb);
    else
        snprintf(buf, sizeof(buf), "%d%%", disk2_pct);
    lv_label_set_text(t2_stor_label2_, buf);
    lv_obj_align_to(t2_stor_label2_, t2_stor_bar2_, LV_ALIGN_CENTER, 0, 0);
}

// ─── Combined UI update ────────────────────────────────────────

void PcInfoDisplay::UpdateUI()
{
    if (!panel_ || !visible_) return;

    lvgl_port_lock(0);
    if (current_theme_ == THEME_GAUGE)
        UpdateTheme1();
    else
        UpdateTheme2();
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

    xTaskCreateWithCaps(PollTask, "pcinfo_poll", POLL_TASK_STACK,
                        this, 3, &poll_task_, MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "PC Info started, theme=%d", current_theme_);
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
