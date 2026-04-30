#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/lcd_display.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "display/lvgl_display/lvgl_image.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "power_save_timer.h"
#include "led/single_led.h"
#include "assets/lang_config.h"
#include "power_manager.h"
#include "otto_controller.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>  // xTaskCreateWithCaps
#include <nvs_flash.h>
#include <atomic>
#include <cerrno>

#include "mcp_server.h"
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <driver/sdspi_host.h>
#include "mp3_player.h"
#include "mp3_player_c.h"
#include "stream_player.h"

// 16px Vietnamese font (generated from Arial, includes U+1EA0-U+1EF9 + fallback to montserrat_14 for LVGL symbols)
extern const lv_font_t font_vietnamese_16;
#include "radio_player.h"
#include "minitv_player.h"
#include "stream_minitv.h"
#include "pc_info_display.h"
#include "telegram_sender.h"
#include "telegram_web.h"
#include <esp_jpeg_dec.h>
#include <esp_lcd_panel_ops.h>
#include "display/lvgl_display/jpg/jpeg_to_image.h"

#include "webserver.h"
#include "qrcode_display.h"
#include "pomodoro_timer.h"
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

// Friend Connect (ESP-NOW peer-to-peer)
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
#include "friend_api_handlers.h"
#include "friend_service.h"
#endif

#define TAG "XINGZHI_CUBE_1_54TFT_WIFI"

// Forward declaration
class XINGZHI_CUBE_1_54TFT_WIFI;

// ====== Global pointers for C interface (must be before class methods) ======
static XINGZHI_CUBE_1_54TFT_WIFI* g_board_instance = nullptr;
static Mp3Player* g_sd_player = nullptr;
static bool g_sd_mounted = false;
static std::vector<std::string>* g_playlist_cache = nullptr;

// ====== Sleep config & music power save (C-accessible from webserver.c) ======
static PowerSaveTimer* g_pst_ptr = nullptr;
static std::atomic<bool> g_music_power_save{false};
static std::atomic<bool> g_music_power_save_applied{false};

extern "C" void set_sleep_config(int sleep_sec, int shutdown_sec) {
    if (g_pst_ptr) {
        g_pst_ptr->SetSleepSeconds(sleep_sec);
        g_pst_ptr->SetShutdownSeconds(shutdown_sec);
        ESP_LOGI(TAG, "Sleep config updated: sleep=%ds, shutdown=%ds", sleep_sec, shutdown_sec);
    }
    // Save to NVS
    nvs_handle_t handle;
    if (nvs_open("sleep_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, "sleep_s", sleep_sec);
        nvs_set_i32(handle, "shut_s", shutdown_sec);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

extern "C" void get_sleep_config(int* sleep_sec, int* shutdown_sec) {
    if (g_pst_ptr) {
        *sleep_sec = g_pst_ptr->GetSleepSeconds();
        *shutdown_sec = g_pst_ptr->GetShutdownSeconds();
    } else {
        *sleep_sec = 60;
        *shutdown_sec = 300;
    }
}

extern "C" void set_music_power_save(int enable) {
    g_music_power_save.store(enable != 0);
    ESP_LOGI(TAG, "Music power save: %s", enable ? "ON" : "OFF");
}

extern "C" int get_music_power_save(void) {
    return g_music_power_save.load() ? 1 : 0;
}

class XINGZHI_CUBE_1_54TFT_WIFI : public WifiBoard {
private:
    Button boot_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    SpiLcdDisplay* display_;
    PowerSaveTimer* power_save_timer_;
    PowerManager* power_manager_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Mp3Player* mp3_player_ = nullptr;
    bool music_mode_ = false;
    bool sd_card_mounted_ = false;
    httpd_handle_t robot_webserver_ = nullptr;

    // Music display overlay (LVGL)
    lv_obj_t* music_panel_ = nullptr;
    lv_obj_t* music_icon_label_ = nullptr;
    lv_obj_t* music_icon_bg_ = nullptr;  // Background circle for icon
    lv_obj_t* music_title_label_ = nullptr;
    lv_obj_t* music_artist_label_ = nullptr;
    lv_obj_t* music_state_label_ = nullptr;
    lv_obj_t* music_track_label_ = nullptr;
    lv_obj_t* music_next_lyric_label_ = nullptr;
    lv_obj_t* music_progress_bar_ = nullptr;
    lv_obj_t* music_time_label_ = nullptr;  // Elapsed / Duration time display
    esp_timer_handle_t music_display_timer_ = nullptr;
    bool music_display_visible_ = false;
    
    // SD Album art circle (large circular area like reference image)
    lv_obj_t* sd_album_inner_ = nullptr;    // Inner filled circle (album art area)
    lv_obj_t* sd_album_icon_ = nullptr;     // Music icon inside circle
    
    // Multi-color arc rings around album (like smartwatch activity rings)
    static constexpr int SD_ARC_RING_COUNT = 3;
    lv_obj_t* sd_arc_rings_[SD_ARC_RING_COUNT] = {nullptr};
    int sd_arc_targets_[SD_ARC_RING_COUNT] = {0};    // Target end angles (bounce to)
    int sd_arc_current_[SD_ARC_RING_COUNT] = {0};    // Current end angles
    int sd_ring_angle_ = 0;                 // Beat counter
    int sd_icon_rotation_ = 0;              // Icon spin angle (0.1 deg units)
    int sd_arc_base_rotation_ = 0;          // Arc rings rotation angle (degrees)
    
    // SD time labels (left elapsed, right total)
    lv_obj_t* sd_time_left_ = nullptr;      // Elapsed time "1:23"
    lv_obj_t* sd_time_right_ = nullptr;     // Remaining / info
    
    // SD control icons row
    lv_obj_t* sd_ctrl_row_ = nullptr;       // Container for control icons
    lv_obj_t* sd_ctrl_prev_ = nullptr;      // |< prev
    lv_obj_t* sd_ctrl_play_ = nullptr;      // || or > play/pause
    lv_obj_t* sd_ctrl_next_ = nullptr;      // >| next
    lv_obj_t* sd_repeat_label_ = nullptr;    // Repeat mode icon (loop/1)
    
    // Spectrum bars for music visualization
    static constexpr int SPECTRUM_BAR_COUNT = 12;
    lv_obj_t* spectrum_bars_[SPECTRUM_BAR_COUNT] = {nullptr};
    int spectrum_heights_[SPECTRUM_BAR_COUNT] = {0};
    uint32_t spectrum_seed_ = 12345;  // For pseudo-random animation

    // Volume popup overlay (LVGL)
    lv_obj_t* volume_popup_ = nullptr;
    lv_obj_t* volume_bar_ = nullptr;
    lv_obj_t* volume_icon_label_ = nullptr;
    lv_obj_t* volume_value_label_ = nullptr;
    esp_timer_handle_t volume_popup_timer_ = nullptr;

    // Playlist selection mode
    bool playlist_selection_mode_ = false;
    int playlist_selected_index_ = 0;
    static constexpr int PLAYLIST_VISIBLE_ITEMS = 5;  // Number of items visible on screen
    lv_obj_t* playlist_panel_ = nullptr;
    lv_obj_t* playlist_title_label_ = nullptr;
    lv_obj_t* playlist_items_[7] = {nullptr};  // Max visible items + buffer
    esp_timer_handle_t playlist_timeout_timer_ = nullptr;

    // Media cycle (double-click BOOT): 0=off→Music, 1=Music→off, 2=off→Radio, 3=Radio→off
    int media_cycle_step_ = 0;

    // Video mode (MiniTV)
    bool minitv_mode_ = false;
    MiniTvPlayer* minitv_player_ = nullptr;

    // Stream mode (HTTP streaming video)
    bool stream_mode_ = false;
    StreamMiniTv* stream_minitv_ = nullptr;
    bool stream_selection_mode_ = false;
    int stream_selected_index_ = 0;
    lv_obj_t* stream_panel_ = nullptr;
    lv_obj_t* stream_title_label_ = nullptr;
    lv_obj_t* stream_items_[5] = {nullptr};
    esp_timer_handle_t stream_selection_timer_ = nullptr;
    static constexpr int STREAM_VISIBLE_ITEMS = 5;
    std::vector<std::string> stream_channel_names_;

    // PC Info display mode (native LVGL watch-face)
    bool pc_info_mode_ = false;
    PcInfoDisplay* pc_info_display_ = nullptr;

    // Pomodoro timer mode
    bool pomodoro_mode_ = false;
    PomodoroTimer* pomodoro_ = nullptr;

    bool video_selection_mode_ = false;
    int video_selected_index_ = 0;
    lv_obj_t* video_panel_ = nullptr;
    lv_obj_t* video_title_label_ = nullptr;
    lv_obj_t* video_items_[7] = {nullptr};
    esp_timer_handle_t video_selection_timer_ = nullptr;
    static constexpr int VIDEO_VISIBLE_ITEMS = 5;

    // Delete confirm dialog (Vol+ held + 2x Vol- in playlist/video selection)
    bool delete_confirm_mode_ = false;
    bool delete_confirm_is_video_ = false;  // true = video file, false = music file
    bool delete_confirm_is_album_ = false;  // true = album image file
    int  delete_confirm_index_ = -1;        // index in playlist to delete
    lv_obj_t* delete_confirm_panel_ = nullptr;
    lv_obj_t* delete_confirm_filename_label_ = nullptr;
    esp_timer_handle_t delete_confirm_timer_ = nullptr;

    // Radio mode
    bool radio_mode_ = false;
    bool radio_ui_layout_done_ = false;     // True when radio layout was already set up (avoid repeating every frame)
    int radio_last_state_ = -1;             // Cache last radio state to avoid redundant updates
    int radio_last_station_ = -1;           // Cache last station index
    bool radio_selection_mode_ = false;     // Radio station selection UI visible
    int radio_selected_index_ = 0;          // Currently highlighted station in selection UI
    int64_t radio_start_time_ = 0;          // esp_timer_get_time when radio started (for elapsed display)
    
    // Album viewer (on-device photo slideshow)
    bool album_selection_mode_ = false;
    bool album_slideshow_mode_ = false;
    int album_selected_index_ = 0;
    int album_slideshow_index_ = 0;
    std::vector<std::string> album_image_list_;
    lv_obj_t* album_panel_ = nullptr;
    lv_obj_t* album_title_label_ = nullptr;
    lv_obj_t* album_items_[5] = {nullptr};
    esp_timer_handle_t album_selection_timeout_timer_ = nullptr;
    uint16_t* album_decoded_buf_ = nullptr;   // PSRAM: 240*240*2 bytes decoded image
    uint16_t* album_dma_buf_ = nullptr;       // DMA-capable internal strip buffer
    TaskHandle_t album_task_handle_ = nullptr;
    volatile bool album_stop_requested_ = false;
    int album_slide_interval_ms_ = 5000;     // 5 seconds per slide
    bool album_auto_advance_ = false;        // true = auto-advance (web-controlled)
    static constexpr int ALBUM_VISIBLE_ITEMS = 5;
    static constexpr int ALBUM_DISPLAY_W = 240;
    static constexpr int ALBUM_DISPLAY_H = 240;
    static constexpr int ALBUM_DMA_ROWS = 4;

    // Volume button combo detection for entering radio mode
    bool volume_up_pressed_ = false;
    bool volume_down_pressed_ = false;
    bool volume_combo_triggered_ = false;  // Suppresses the 2nd release click after a combo

    // Walkie-talkie mode (entered via Vol+ hold + double Vol-)
    bool walkie_mode_ = false;
    bool walkie_call_active_ = false;  // Whether TX call is active in walkie mode

    // Walkie-talkie UI panel
    lv_obj_t* walkie_panel_ = nullptr;
    lv_obj_t* walkie_status_label_ = nullptr;
    lv_obj_t* walkie_hint_label_ = nullptr;
    static constexpr int WALKIE_BAR_COUNT = 16;
    lv_obj_t* walkie_bars_[WALKIE_BAR_COUNT] = {nullptr};
    int walkie_bar_heights_[WALKIE_BAR_COUNT] = {0};
    esp_timer_handle_t walkie_anim_timer_ = nullptr;

    // App Menu (BOOT long press)
    enum AppMenuItem {
        APP_MENU_AI = 0,       // Trợ lý AI
        APP_MENU_MUSIC,        // Nhạc SD
        APP_MENU_VIDEO,        // Video player
        APP_MENU_STREAM,       // Stream video
        APP_MENU_ALBUM,        // Album ảnh SD Card
        APP_MENU_RADIO,        // Radio online
        APP_MENU_WALKIE,       // Bộ đàm
        APP_MENU_CLOCK,        // Đồng hồ
        APP_MENU_PCINFO,       // PC Info monitor
        APP_MENU_QR,           // QR code điều khiển
        APP_MENU_POMODORO,     // Pomodoro timer
        APP_MENU_COUNT
    };
    bool app_menu_visible_ = false;
    int app_menu_selected_ = 0;
    lv_obj_t* app_menu_panel_ = nullptr;
    lv_obj_t* app_menu_icons_[APP_MENU_COUNT] = {nullptr};
    lv_obj_t* app_menu_labels_[APP_MENU_COUNT] = {nullptr};
    lv_obj_t* app_menu_bgs_[APP_MENU_COUNT] = {nullptr};
    esp_timer_handle_t app_menu_timer_ = nullptr;
    
    // Radio UI panel (LVGL)
    lv_obj_t* radio_panel_ = nullptr;
    lv_obj_t* radio_title_label_ = nullptr;
    lv_obj_t* radio_station_items_[7] = {nullptr};  // Visible station items
    esp_timer_handle_t radio_selection_timer_ = nullptr;
    static constexpr int RADIO_VISIBLE_ITEMS = 5;

    // Clock display (dt78-style with color arcs)
    lv_obj_t* clock_panel_ = nullptr;
    lv_obj_t* clock_hour_label_ = nullptr;
    lv_obj_t* clock_minute_label_ = nullptr;
    lv_obj_t* clock_date_label_ = nullptr;
    lv_obj_t* clock_day_label_ = nullptr;
    lv_obj_t* clock_batt_label_ = nullptr;
    static constexpr int CLOCK_ARC_COUNT = 3;
    lv_obj_t* clock_arcs_[CLOCK_ARC_COUNT] = {nullptr};
    int clock_arc_rotation_ = 0;  // Animation rotation angle
    bool clock_display_visible_ = false;
    esp_timer_handle_t clock_display_timer_ = nullptr;

    // Format milliseconds as "M:SS" string
    static std::string FormatTimeMs(int64_t ms) {
        if (ms < 0) ms = 0;
        int total_sec = (int)(ms / 1000);
        int minutes = total_sec / 60;
        int seconds = total_sec % 60;
        char buf[16];
        snprintf(buf, sizeof(buf), "%d:%02d", minutes, seconds);
        return std::string(buf);
    }

    // Sanitize a string to valid UTF-8 for safe LVGL display.
    // Replaces any invalid/incomplete UTF-8 sequences with '?'
    static std::string SanitizeUtf8(const std::string& input) {
        std::string out;
        out.reserve(input.size());
        size_t i = 0;
        while (i < input.size()) {
            unsigned char c = (unsigned char)input[i];
            int seq = 0;
            if      (c < 0x80)               seq = 1;
            else if ((c & 0xE0) == 0xC0)     seq = 2;
            else if ((c & 0xF0) == 0xE0)     seq = 3;
            else if ((c & 0xF8) == 0xF0)     seq = 4;
            else { out += '?'; i++; continue; }  // invalid lead byte

            if (i + seq > input.size()) { out += '?'; break; }  // truncated

            bool ok = true;
            for (int k = 1; k < seq; k++) {
                if (((unsigned char)input[i + k] & 0xC0) != 0x80) { ok = false; break; }
            }
            if (ok) {
                out.append(input, i, seq);
            } else {
                out += '?';
            }
            i += seq;
        }
        return out;
    }

    // Strip unsupported glyphs: check each UTF-8 codepoint against the active LVGL font,
    // replace missing glyphs with closest ASCII base letter.
    std::string StripUnsupportedGlyphs(const std::string& input, const lv_font_t* font) {
        if (!font) return input;
        // Vietnamese decomposition: map codepoint -> ASCII base char
        static const struct { uint32_t cp; char base; } viet_map[] = {
            // Latin Extended-A
            {0x0102, 'A'}, {0x0103, 'a'}, // Ă ă
            {0x0110, 'D'}, {0x0111, 'd'}, // Đ đ
            // Latin Extended-B
            {0x01A0, 'O'}, {0x01A1, 'o'}, // Ơ ơ
            {0x01AF, 'U'}, {0x01B0, 'u'}, // Ư ư
            // Latin Extended Additional (Vietnamese block U+1EA0..U+1EF9)
            {0x1EA0, 'A'}, {0x1EA1, 'a'}, {0x1EA2, 'A'}, {0x1EA3, 'a'},
            {0x1EA4, 'A'}, {0x1EA5, 'a'}, {0x1EA6, 'A'}, {0x1EA7, 'a'},
            {0x1EA8, 'A'}, {0x1EA9, 'a'}, {0x1EAA, 'A'}, {0x1EAB, 'a'},
            {0x1EAC, 'A'}, {0x1EAD, 'a'}, {0x1EAE, 'A'}, {0x1EAF, 'a'},
            {0x1EB0, 'A'}, {0x1EB1, 'a'}, {0x1EB2, 'A'}, {0x1EB3, 'a'},
            {0x1EB4, 'A'}, {0x1EB5, 'a'}, {0x1EB6, 'A'}, {0x1EB7, 'a'},
            {0x1EB8, 'E'}, {0x1EB9, 'e'}, {0x1EBA, 'E'}, {0x1EBB, 'e'},
            {0x1EBC, 'E'}, {0x1EBD, 'e'}, {0x1EBE, 'E'}, {0x1EBF, 'e'},
            {0x1EC0, 'E'}, {0x1EC1, 'e'}, {0x1EC2, 'E'}, {0x1EC3, 'e'},
            {0x1EC4, 'E'}, {0x1EC5, 'e'}, {0x1EC6, 'E'}, {0x1EC7, 'e'},
            {0x1EC8, 'I'}, {0x1EC9, 'i'}, {0x1ECA, 'I'}, {0x1ECB, 'i'},
            {0x1ECC, 'O'}, {0x1ECD, 'o'}, {0x1ECE, 'O'}, {0x1ECF, 'o'},
            {0x1ED0, 'O'}, {0x1ED1, 'o'}, {0x1ED2, 'O'}, {0x1ED3, 'o'},
            {0x1ED4, 'O'}, {0x1ED5, 'o'}, {0x1ED6, 'O'}, {0x1ED7, 'o'},
            {0x1ED8, 'O'}, {0x1ED9, 'o'}, {0x1EDA, 'O'}, {0x1EDB, 'o'},
            {0x1EDC, 'O'}, {0x1EDD, 'o'}, {0x1EDE, 'O'}, {0x1EDF, 'o'},
            {0x1EE0, 'O'}, {0x1EE1, 'o'}, {0x1EE2, 'O'}, {0x1EE3, 'o'},
            {0x1EE4, 'U'}, {0x1EE5, 'u'}, {0x1EE6, 'U'}, {0x1EE7, 'u'},
            {0x1EE8, 'U'}, {0x1EE9, 'u'}, {0x1EEA, 'U'}, {0x1EEB, 'u'},
            {0x1EEC, 'U'}, {0x1EED, 'u'}, {0x1EEE, 'U'}, {0x1EEF, 'u'},
            {0x1EF0, 'U'}, {0x1EF1, 'u'},
            {0x1EF2, 'Y'}, {0x1EF3, 'y'}, {0x1EF4, 'Y'}, {0x1EF5, 'y'},
            {0x1EF6, 'Y'}, {0x1EF7, 'y'}, {0x1EF8, 'Y'}, {0x1EF9, 'y'},
            // Common diacritics (Latin-1 Supplement) - fallback if font missing
            {0x00C0, 'A'}, {0x00C1, 'A'}, {0x00C2, 'A'}, {0x00C3, 'A'},
            {0x00C8, 'E'}, {0x00C9, 'E'}, {0x00CA, 'E'},
            {0x00CC, 'I'}, {0x00CD, 'I'},
            {0x00D2, 'O'}, {0x00D3, 'O'}, {0x00D4, 'O'}, {0x00D5, 'O'},
            {0x00D9, 'U'}, {0x00DA, 'U'}, {0x00DD, 'Y'},
            {0x00E0, 'a'}, {0x00E1, 'a'}, {0x00E2, 'a'}, {0x00E3, 'a'},
            {0x00E8, 'e'}, {0x00E9, 'e'}, {0x00EA, 'e'},
            {0x00EC, 'i'}, {0x00ED, 'i'},
            {0x00F2, 'o'}, {0x00F3, 'o'}, {0x00F4, 'o'}, {0x00F5, 'o'},
            {0x00F9, 'u'}, {0x00FA, 'u'}, {0x00FD, 'y'},
            {0, 0}
        };

        std::string out;
        out.reserve(input.size());
        size_t i = 0;
        while (i < input.size()) {
            unsigned char c = (unsigned char)input[i];
            uint32_t cp = 0;
            int seq = 0;
            if (c < 0x80) { cp = c; seq = 1; }
            else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; seq = 2; }
            else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; seq = 3; }
            else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; seq = 4; }
            else { out += '?'; i++; continue; }

            if (i + seq > input.size()) { out += '?'; break; }
            bool valid = true;
            for (int k = 1; k < seq; k++) {
                unsigned char cb = (unsigned char)input[i + k];
                if ((cb & 0xC0) != 0x80) { valid = false; break; }
                cp = (cp << 6) | (cb & 0x3F);
            }
            if (!valid) { out += '?'; i++; continue; }

            // Check if font has this glyph (LVGL 9: also check is_placeholder)
            lv_font_glyph_dsc_t gdsc;
            lv_memzero(&gdsc, sizeof(gdsc));
            if (cp < 0x80 || (lv_font_get_glyph_dsc(font, &gdsc, cp, 0) && !gdsc.is_placeholder)) {
                // Font genuinely has glyph - keep original bytes
                out.append(input, i, seq);
            } else {
                // Glyph missing - try Vietnamese fallback map
                bool found = false;
                for (int m = 0; viet_map[m].cp != 0; m++) {
                    if (viet_map[m].cp == cp) {
                        out += viet_map[m].base;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    out += '?';  // Unknown missing glyph
                }
            }
            i += seq;
        }
        return out;
    }

    // Get text font from theme (supports Vietnamese/Chinese), fallback to montserrat
    const lv_font_t* GetTextFont() {
        if (display_ && display_->GetTheme()) {
            auto lvgl_theme = static_cast<LvglTheme*>(display_->GetTheme());
            if (lvgl_theme && lvgl_theme->text_font()) {
                return lvgl_theme->text_font()->font();
            }
        }
        return &lv_font_montserrat_14;  // Fallback for icons/ASCII only
    }
    
    // Simple pseudo-random for spectrum animation variation
    uint32_t NextRandom() {
        spectrum_seed_ = spectrum_seed_ * 1103515245 + 12345;
        return (spectrum_seed_ / 65536) % 32768;
    }
    
    // Update spectrum bars animation based on actual audio energy
    void UpdateSpectrumBars(bool playing) {
        if (!music_panel_) return;
        
        // Get actual audio energy (0.0 - 1.0) — stub: no LED driver
        float energy = 0.5f;
        
        for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
            if (!spectrum_bars_[i]) continue;
            
            int target_height;
            if (playing && energy > 0.01f) {
                // Original: base height from energy (5-50 pixels)
                int base_height = (int)(5 + energy * 45);
                // Add random variation (-10 to +10 pixels) for different bars
                int variation = (int)((NextRandom() % 21) - 10);
                // Apply position-based multiplier (center bars higher)
                float position_factor = 1.0f - 0.3f * abs(i - SPECTRUM_BAR_COUNT/2) / (float)(SPECTRUM_BAR_COUNT/2);
                target_height = (int)((base_height + variation) * position_factor);
                // Clamp to valid range
                if (target_height < 5) target_height = 5;
                if (target_height > 55) target_height = 55;
            } else if (playing) {
                // Playing but very low energy - show minimal movement
                target_height = 5 + (NextRandom() % 8);
            } else {
                // Paused/stopped - low idle heights
                target_height = 5 + (NextRandom() % 8);
            }
            
            // Smooth interpolation for fluid animation
            spectrum_heights_[i] = (spectrum_heights_[i] * 2 + target_height) / 3;
            
            lv_obj_set_height(spectrum_bars_[i], spectrum_heights_[i]);
            lv_obj_align(spectrum_bars_[i], LV_ALIGN_BOTTOM_MID, 
                        (i - SPECTRUM_BAR_COUNT/2) * 16 + 8, -10);
        }
    }

    // ===== App Menu (BOOT long press) =====
    void CreateAppMenu() {
        if (app_menu_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // Full-screen black panel
        app_menu_panel_ = lv_obj_create(screen);
        lv_obj_set_size(app_menu_panel_, 240, 240);
        lv_obj_align(app_menu_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(app_menu_panel_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(app_menu_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(app_menu_panel_, 0, 0);
        lv_obj_set_style_radius(app_menu_panel_, 0, 0);
        lv_obj_set_style_pad_all(app_menu_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(app_menu_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_scroll_dir(app_menu_panel_, LV_DIR_VER);
        lv_obj_set_flex_flow(app_menu_panel_, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(app_menu_panel_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_top(app_menu_panel_, 4, 0);
        lv_obj_set_style_pad_bottom(app_menu_panel_, 4, 0);
        lv_obj_set_style_pad_row(app_menu_panel_, 2, 0);
        lv_obj_add_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
        
        // Title with bottom border separator (dt78 style)
        lv_obj_t* title = lv_label_create(app_menu_panel_);
        lv_obj_set_width(title, 180);
        lv_obj_set_height(title, LV_SIZE_CONTENT);
        lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(title, LV_SYMBOL_SETTINGS " Menu");
        lv_obj_set_style_border_color(title, lv_color_hex(0x444444), 0);
        lv_obj_set_style_border_opa(title, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(title, 1, 0);
        lv_obj_set_style_border_side(title, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_pad_bottom(title, 4, 0);
        
        // Menu items: each is a horizontal row panel with icon + label
        const char* icons[] = { LV_SYMBOL_EYE_OPEN, LV_SYMBOL_AUDIO, LV_SYMBOL_VIDEO, LV_SYMBOL_DOWNLOAD, LV_SYMBOL_IMAGE, LV_SYMBOL_WIFI, LV_SYMBOL_CALL, LV_SYMBOL_BELL, LV_SYMBOL_CHARGE, LV_SYMBOL_IMAGE, LV_SYMBOL_PAUSE };
        const char* labels[] = { "AI", "Music", "Video", "Stream", "Album", "Radio", "B\xe1\xbb\x99 \xc4\x91\xc3\xa0m", "Clock", "PC Info", "QR Code", "Pomodoro" };
        const uint32_t colors[] = { 0xe74c3c, 0x3498db, 0x9b59b6, 0x1abc9c, 0x27ae60, 0xe67e22, 0x2ecc71, 0x17a2b8, 0x66FFCC, 0xf1c40f, 0x4A90E2 };
        
        for (int i = 0; i < APP_MENU_COUNT; i++) {
            // Row container
            app_menu_bgs_[i] = lv_obj_create(app_menu_panel_);
            lv_obj_set_width(app_menu_bgs_[i], 200);
            lv_obj_set_height(app_menu_bgs_[i], 38);
            lv_obj_clear_flag(app_menu_bgs_[i], LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(app_menu_bgs_[i], LV_OBJ_FLAG_SNAPPABLE);
            lv_obj_set_style_radius(app_menu_bgs_[i], 8, 0);
            lv_obj_set_style_bg_color(app_menu_bgs_[i], lv_color_hex(0x000000), 0);
            lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(app_menu_bgs_[i], lv_color_hex(0x333333), 0);
            lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(app_menu_bgs_[i], 1, 0);
            lv_obj_set_style_border_side(app_menu_bgs_[i], LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_pad_left(app_menu_bgs_[i], 8, 0);
            lv_obj_set_style_pad_right(app_menu_bgs_[i], 8, 0);
            lv_obj_set_style_pad_top(app_menu_bgs_[i], 0, 0);
            lv_obj_set_style_pad_bottom(app_menu_bgs_[i], 0, 0);
            
            // Icon (left side, colored)
            app_menu_icons_[i] = lv_label_create(app_menu_bgs_[i]);
            lv_obj_set_style_text_font(app_menu_icons_[i], &lv_font_montserrat_20, 0);
            lv_obj_set_style_text_color(app_menu_icons_[i], lv_color_hex(colors[i]), 0);
            lv_label_set_text(app_menu_icons_[i], icons[i]);
            lv_obj_align(app_menu_icons_[i], LV_ALIGN_LEFT_MID, 4, 0);
            
            // Label (right of icon)
            app_menu_labels_[i] = lv_label_create(app_menu_bgs_[i]);
            lv_obj_set_style_text_font(app_menu_labels_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0xcccccc), 0);
            lv_label_set_text(app_menu_labels_[i], labels[i]);
            lv_obj_align(app_menu_labels_[i], LV_ALIGN_LEFT_MID, 38, 0);
        }
        
        // Hint at bottom
        lv_obj_t* hint = lv_label_create(app_menu_panel_);
        lv_obj_set_style_pad_top(hint, 4, 0);
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn  |  BOOT = m\xe1\xbb\x9f");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x555555), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        
        // Auto-hide timer (8 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideAppMenu();
        };
        timer_args.arg = this;
        timer_args.name = "app_menu_timeout";
        esp_timer_create(&timer_args, &app_menu_timer_);
        
        lvgl_port_unlock();
    }
    
    void UpdateAppMenuSelection() {
        if (!app_menu_panel_) return;
        
        lvgl_port_lock(0);
        const uint32_t item_colors[] = { 0xe74c3c, 0x3498db, 0x9b59b6, 0x1abc9c, 0x27ae60, 0xe67e22, 0x2ecc71, 0x17a2b8, 0x66FFCC, 0xf1c40f, 0x4A90E2 };
        for (int i = 0; i < APP_MENU_COUNT; i++) {
            if (i == app_menu_selected_) {
                // Selected: colored bg glow, white text, thicker border
                lv_obj_set_style_bg_color(app_menu_bgs_[i], lv_color_hex(0x1a1a2e), 0);
                lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_COVER, 0);
                lv_obj_set_style_border_color(app_menu_bgs_[i], lv_color_hex(item_colors[i]), 0);
                lv_obj_set_style_border_width(app_menu_bgs_[i], 2, 0);
                lv_obj_set_style_border_side(app_menu_bgs_[i], LV_BORDER_SIDE_FULL, 0);
                lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_70, 0);
                lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0xffffff), 0);
            } else {
                // Unselected: transparent bg, subtle bottom border, dim text
                lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_color(app_menu_bgs_[i], lv_color_hex(0x333333), 0);
                lv_obj_set_style_border_width(app_menu_bgs_[i], 1, 0);
                lv_obj_set_style_border_side(app_menu_bgs_[i], LV_BORDER_SIDE_BOTTOM, 0);
                lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_COVER, 0);
                lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0x888888), 0);
            }
        }
        // Scroll selected item into view
        if (app_menu_bgs_[app_menu_selected_]) {
            lv_obj_scroll_to_view(app_menu_bgs_[app_menu_selected_], LV_ANIM_ON);
        }
        lvgl_port_unlock();
        
        // Reset timeout
        esp_timer_stop(app_menu_timer_);
        esp_timer_start_once(app_menu_timer_, 8000000);  // 8 seconds
    }
    
    void ShowAppMenu() {
        if (app_menu_visible_) return;
        
        if (!app_menu_panel_) CreateAppMenu();
        if (!app_menu_panel_) return;
        
        app_menu_visible_ = true;
        app_menu_selected_ = 0;
        
        UpdateAppMenuSelection();
        
        lvgl_port_lock(0);
        lv_obj_scroll_to_y(app_menu_panel_, 0, LV_ANIM_OFF);
        lv_obj_remove_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide other panels
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        if (clock_panel_) lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        clock_display_visible_ = false;
        
        esp_timer_start_once(app_menu_timer_, 8000000);
    }
    
    void HideAppMenu() {
        if (!app_menu_visible_) return;
        app_menu_visible_ = false;
        
        if (app_menu_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
            // Restore music panel if in music mode
            if (music_panel_ && music_mode_) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
        
        if (app_menu_timer_) esp_timer_stop(app_menu_timer_);
    }
    
    void AppMenuMoveLeft() {
        if (!app_menu_visible_) return;
        app_menu_selected_--;
        if (app_menu_selected_ < 0) app_menu_selected_ = APP_MENU_COUNT - 1;
        UpdateAppMenuSelection();
    }
    
    void AppMenuMoveRight() {
        if (!app_menu_visible_) return;
        app_menu_selected_++;
        if (app_menu_selected_ >= APP_MENU_COUNT) app_menu_selected_ = 0;
        UpdateAppMenuSelection();
    }
    
    // Stop all running apps before launching a new one
    void StopAllApps() {
        if (music_mode_) StopMusicMode();
        if (radio_mode_) StopRadio();
        if (minitv_mode_) StopVideoMode();
        if (stream_mode_) StopStreamMode();
        if (stream_selection_mode_) HideStreamSelection();
        if (album_slideshow_mode_) StopAlbumSlideshow();
        if (album_selection_mode_) HideAlbumSelection();
        if (clock_display_visible_) ShowClockDisplay(false);
        if (pc_info_mode_) StopPcInfoMode();
        if (pomodoro_mode_) ExitPomodoroMode();
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        if (walkie_mode_) ExitWalkieMode();
#endif
        // Stop any streaming music
        int stream_state = StreamPlayer_GetState();
        if (stream_state == 2 || stream_state == 3) {
            StreamPlayer_Stop();
        }
    }

    void AppMenuSelect() {
        if (!app_menu_visible_) return;
        int selected = app_menu_selected_;
        HideAppMenu();
        
        switch (selected) {
            case APP_MENU_AI:
                StopAllApps();
                {
                    auto& app = Application::GetInstance();
                    app.SetDeviceState(kDeviceStateIdle);
                }
                break;

            case APP_MENU_WALKIE:
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
                if (walkie_mode_) {
                    ExitWalkieMode();
                } else {
                    StopAllApps();
                    EnterWalkieMode();
                }
#else
                GetDisplay()->ShowNotification("Friend Connect chua bat");
#endif
                break;
                
            case APP_MENU_MUSIC:
                if (music_mode_) {
                    // Already in music mode → show playlist
                    if (mp3_player_ && mp3_player_->GetPlaylistSize() > 0) {
                        ShowPlaylistSelection();
                    }
                } else {
                    StopAllApps();
                    StartMusicMode(false, true);
                }
                break;
                
            case APP_MENU_RADIO:
                if (!radio_mode_) StopAllApps();
                ShowRadioSelection();
                break;

            case APP_MENU_VIDEO:
                if (!minitv_mode_) StopAllApps();
                ShowVideoSelection();
                break;

            case APP_MENU_STREAM:
                if (!stream_mode_) StopAllApps();
                ShowStreamSelection();
                break;

            case APP_MENU_CLOCK:
                StopAllApps();
                ShowClockDisplay(true);
                break;

            case APP_MENU_PCINFO:
                StopAllApps();
                StartPcInfoMode();
                break;

            case APP_MENU_QR: {
                char qr_url[64] = "http://robot";
                esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                if (netif) {
                    esp_netif_ip_info_t ip_info;
                    if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                        snprintf(qr_url, sizeof(qr_url), "http://" IPSTR, IP2STR(&ip_info.ip));
                    }
                }
                qrcode_display_show(qr_url, 15000);  // 15 giây
                break;
            }

            case APP_MENU_ALBUM:
                StopAllApps();
                ShowAlbumSelection();
                break;

            case APP_MENU_POMODORO:
                StopAllApps();
                EnterPomodoroMode();
                break;
        }
    }

    void EnterPomodoroMode() {
        if (!pomodoro_) {
            lvgl_port_lock(0);
            auto* screen = lv_screen_active();
            lvgl_port_unlock();
            pomodoro_ = new PomodoroTimer();
            pomodoro_->Initialize(screen);
            // Play pomodoro.mp3 from SD card when a focus session ends
            pomodoro_->OnFocusEnd([this]() {
                if (mp3_player_) mp3_player_->Play("/sdcard/pomodoro.mp3");
            });
        }
        pomodoro_mode_ = true;
        pomodoro_->Show();
    }

    void ExitPomodoroMode() {
        pomodoro_mode_ = false;
        if (pomodoro_) pomodoro_->Hide();
    }

    // ===== Playlist Selection UI =====
    void CreatePlaylistSelection() {
        if (playlist_panel_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // Full-screen panel for playlist selection
        playlist_panel_ = lv_obj_create(screen);
        lv_obj_set_size(playlist_panel_, 240, 240);
        lv_obj_align(playlist_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(playlist_panel_, lv_color_hex(0x1a1a2e), 0);
        lv_obj_set_style_bg_grad_color(playlist_panel_, lv_color_hex(0x16213e), 0);
        lv_obj_set_style_bg_grad_dir(playlist_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_width(playlist_panel_, 0, 0);
        lv_obj_set_style_radius(playlist_panel_, 0, 0);
        lv_obj_set_style_pad_all(playlist_panel_, 0, 0);
        lv_obj_add_flag(playlist_panel_, LV_OBJ_FLAG_HIDDEN);
        
        // Title label
        playlist_title_label_ = lv_label_create(playlist_panel_);
        lv_obj_set_style_text_font(playlist_title_label_, GetTextFont(), 0);
        lv_obj_set_style_text_color(playlist_title_label_, lv_color_hex(0x3498db), 0);
        lv_label_set_text(playlist_title_label_, LV_SYMBOL_LIST " Ch\xe1\xbb\x8dn b\xc3\xa0i h\xc3\xa1t");
        lv_obj_align(playlist_title_label_, LV_ALIGN_TOP_MID, 0, 10);
        
        // Create playlist item labels (5 visible items)
        for (int i = 0; i < PLAYLIST_VISIBLE_ITEMS; i++) {
            playlist_items_[i] = lv_label_create(playlist_panel_);
            lv_obj_set_style_text_font(playlist_items_[i], GetTextFont(), 0);
            lv_obj_set_style_text_color(playlist_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(playlist_items_[i], 220);
            lv_obj_set_style_pad_left(playlist_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(playlist_items_[i], 5, 0);
            lv_label_set_long_mode(playlist_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(playlist_items_[i], "");
            lv_obj_align(playlist_items_[i], LV_ALIGN_TOP_LEFT, 5, 40 + i * 38);
        }
        
        // Auto-hide timer (10 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HidePlaylistSelection();
        };
        timer_args.arg = this;
        timer_args.name = "playlist_timeout";
        esp_timer_create(&timer_args, &playlist_timeout_timer_);
        
        lvgl_port_unlock();
    }

    void ShowPlaylistSelection() {
        if (!playlist_panel_) {
            CreatePlaylistSelection();
        }
        if (!playlist_panel_ || !mp3_player_) return;
        
        playlist_selection_mode_ = true;
        // Start at current playing index
        playlist_selected_index_ = mp3_player_->GetCurrentIndex();
        if (playlist_selected_index_ < 0) playlist_selected_index_ = 0;
        
        UpdatePlaylistSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(playlist_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide music panel while selecting
        if (music_panel_) {
            lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
        
    }

    void UpdatePlaylistSelection() {
        if (!playlist_panel_ || !mp3_player_) return;
        
        int playlist_size = mp3_player_->GetPlaylistSize();
        if (playlist_size == 0) return;
        
        // Calculate visible range (center selected item)
        int start_index = playlist_selected_index_ - PLAYLIST_VISIBLE_ITEMS / 2;
        if (start_index < 0) start_index = 0;
        if (start_index + PLAYLIST_VISIBLE_ITEMS > playlist_size) {
            start_index = playlist_size - PLAYLIST_VISIBLE_ITEMS;
            if (start_index < 0) start_index = 0;
        }
        
        lvgl_port_lock(0);
        
        // Update title with count
        char title[64];
        snprintf(title, sizeof(title), LV_SYMBOL_LIST " Ch\xe1\xbb\x8dn b\xc3\xa0i (%d/%d)", 
                 playlist_selected_index_ + 1, playlist_size);
        lv_label_set_text(playlist_title_label_, title);
        
        // Update visible items
        for (int i = 0; i < PLAYLIST_VISIBLE_ITEMS; i++) {
            int item_index = start_index + i;
            
            if (item_index >= playlist_size) {
                lv_label_set_text(playlist_items_[i], "");
                lv_obj_set_style_bg_opa(playlist_items_[i], LV_OPA_0, 0);
                continue;
            }
            
            // Get track name (extract filename without path and extension)
            std::string track = mp3_player_->GetPlaylistEntry(item_index);
            size_t pos = track.find_last_of("/");
            std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
            size_t ext = name.find_last_of(".");
            if (ext != std::string::npos) name = name.substr(0, ext);
            
            // Format: index. name
            char item_text[128];
            snprintf(item_text, sizeof(item_text), "%d. %s", item_index + 1, SanitizeUtf8(name).c_str());
            lv_label_set_text(playlist_items_[i], item_text);
            
            // Highlight selected item
            if (item_index == playlist_selected_index_) {
                lv_obj_set_style_bg_color(playlist_items_[i], lv_color_hex(0x3498db), 0);
                lv_obj_set_style_bg_opa(playlist_items_[i], LV_OPA_50, 0);
                lv_obj_set_style_text_color(playlist_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(playlist_items_[i], 5, 0);
            } else {
                lv_obj_set_style_bg_opa(playlist_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(playlist_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        
        lvgl_port_unlock();
    }

    void HidePlaylistSelection() {
        if (delete_confirm_mode_) return;

        playlist_selection_mode_ = false;
        HideDeleteConfirm();  // cancel any pending delete confirm
        
        if (playlist_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(playlist_panel_, LV_OBJ_FLAG_HIDDEN);
            // Show music panel again
            if (music_panel_ && music_mode_) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
    }

    void PlaylistMoveUp() {
        if (!playlist_selection_mode_ || !mp3_player_) return;
        
        playlist_selected_index_--;
        if (playlist_selected_index_ < 0) {
            playlist_selected_index_ = mp3_player_->GetPlaylistSize() - 1;
        }
        UpdatePlaylistSelection();
    }

    void PlaylistMoveDown() {
        if (!playlist_selection_mode_ || !mp3_player_) return;
        
        playlist_selected_index_++;
        if (playlist_selected_index_ >= mp3_player_->GetPlaylistSize()) {
            playlist_selected_index_ = 0;
        }
        UpdatePlaylistSelection();
    }

    void PlaylistSelectCurrent() {
        if (!playlist_selection_mode_ || !mp3_player_) return;
        
        int idx = playlist_selected_index_;
        HidePlaylistSelection();
        
        // Play the selected track
        mp3_player_->PlayAt(idx);
        GetDisplay()->ShowNotification("\xc4\x90" "ang ph\xc3\xa1t...");
    }

    // ===== Album Viewer (on-device photo slideshow) =====

    void ScanAlbumImages() {
        album_image_list_.clear();
        const char* base = "/sdcard";
        DIR* d = opendir(base);
        if (!d) return;
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_type != DT_REG) continue;
            std::string name(e->d_name);
            if (name.empty() || name[0] == '.') continue;
            // Check extension (case-insensitive)
            std::string lower = name;
            for (auto& c : lower) c = tolower((unsigned char)c);
            if (lower.size() > 4 &&
                (lower.compare(lower.size()-4, 4, ".jpg") == 0 ||
                 lower.compare(lower.size()-5, 5, ".jpeg") == 0)) {
                album_image_list_.push_back(std::string(base) + "/" + name);
            }
        }
        closedir(d);
        // Sort by name for consistent order
        std::sort(album_image_list_.begin(), album_image_list_.end());
    }

    // Decode a JPEG file into out_buf (240x240 RGB565). Returns true on success.
    // NOTE: esp_jpeg_dec only supports Baseline JPEG.
    //       Progressive JPEG, JPEG2000, or non-JPEG files renamed to .jpg will fail.
    bool DecodeJpegToBuffer(const std::string& path, uint16_t* out_buf) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) {
            ESP_LOGW("Album", "Cannot open: %s", path.c_str());
            return false;
        }
        fseek(f, 0, SEEK_END);
        size_t file_size = (size_t)ftell(f);
        fseek(f, 0, SEEK_SET);
        if (file_size < 4 || file_size > 2 * 1024 * 1024) {
            ESP_LOGW("Album", "Bad file size (%u): %s", (unsigned)file_size, path.c_str());
            fclose(f);
            return false;
        }

        // Check JPEG SOI marker (0xFF 0xD8) before allocating big buffer
        uint8_t magic[2];
        if (fread(magic, 1, 2, f) != 2 || magic[0] != 0xFF || magic[1] != 0xD8) {
            ESP_LOGW("Album", "Not a JPEG (magic: %02X %02X): %s",
                     magic[0], magic[1], path.c_str());
            fclose(f);
            return false;
        }
        fseek(f, 0, SEEK_SET);

        uint8_t* jpeg_buf = (uint8_t*)heap_caps_malloc(file_size, MALLOC_CAP_SPIRAM);
        if (!jpeg_buf) {
            ESP_LOGW("Album", "No mem for JPEG input (%u bytes)", (unsigned)file_size);
            fclose(f); return false;
        }
        if (fread(jpeg_buf, 1, file_size, f) != file_size) {
            fclose(f); heap_caps_free(jpeg_buf); return false;
        }
        fclose(f);

        // First pass: parse header to get dimensions
        jpeg_dec_config_t jpeg_cfg = DEFAULT_JPEG_DEC_CONFIG();
        jpeg_cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
        jpeg_cfg.rotate = JPEG_ROTATE_0D;

        jpeg_dec_handle_t jpeg_dec = nullptr;
        jpeg_error_t jret = jpeg_dec_open(&jpeg_cfg, &jpeg_dec);
        if (jret != JPEG_ERR_OK) {
            ESP_LOGW("Album", "jpeg_dec_open fail (%d): %s", jret, path.c_str());
            heap_caps_free(jpeg_buf); return false;
        }

        jpeg_dec_io_t jpeg_io = {};
        jpeg_io.inbuf = jpeg_buf;
        jpeg_io.inbuf_len = (int)file_size;

        jpeg_dec_header_info_t hdr = {};
        jret = jpeg_dec_parse_header(jpeg_dec, &jpeg_io, &hdr);
        if (jret != JPEG_ERR_OK) {
            ESP_LOGW("Album", "Header parse fail (%d): %s", jret, path.c_str());
            jpeg_dec_close(jpeg_dec); heap_caps_free(jpeg_buf); return false;
        }

        int img_w = hdr.width;
        int img_h = hdr.height;
        jpeg_dec_close(jpeg_dec);
        jpeg_dec = nullptr;

        ESP_LOGI("Album", "Image %s: %dx%d (%u bytes)",
                 path.c_str(), img_w, img_h, (unsigned)file_size);

        // Calculate scale target — use decoder's built-in downscale (multiples of 8).
        // Target: fit within ALBUM_DISPLAY_W x ALBUM_DISPLAY_H while preserving aspect ratio.
        int target_w = img_w;
        int target_h = img_h;
        if (img_w > ALBUM_DISPLAY_W || img_h > ALBUM_DISPLAY_H) {
            float scale_x = (float)ALBUM_DISPLAY_W / img_w;
            float scale_y = (float)ALBUM_DISPLAY_H / img_h;
            float scale = std::min(scale_x, scale_y);
            target_w = ((int)(img_w * scale) / 8) * 8;
            target_h = ((int)(img_h * scale) / 8) * 8;
            if (target_w < 8) target_w = 8;
            if (target_h < 8) target_h = 8;
        }

        // Second pass: decode with scale
        jpeg_dec_config_t cfg2 = DEFAULT_JPEG_DEC_CONFIG();
        cfg2.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
        cfg2.rotate = JPEG_ROTATE_0D;
        if (target_w != img_w || target_h != img_h) {
            cfg2.scale.width  = (uint16_t)target_w;
            cfg2.scale.height = (uint16_t)target_h;
        }

        jret = jpeg_dec_open(&cfg2, &jpeg_dec);
        if (jret != JPEG_ERR_OK) {
            heap_caps_free(jpeg_buf); return false;
        }

        // Re-parse header (required after open)
        jpeg_io.inbuf = jpeg_buf;
        jpeg_io.inbuf_len = (int)file_size;
        jpeg_io.inbuf_remain = 0;
        hdr = {};
        jret = jpeg_dec_parse_header(jpeg_dec, &jpeg_io, &hdr);
        if (jret != JPEG_ERR_OK) {
            jpeg_dec_close(jpeg_dec); heap_caps_free(jpeg_buf); return false;
        }

        // Get exact output buffer size from decoder
        int outbuf_len = 0;
        jret = jpeg_dec_get_outbuf_len(jpeg_dec, &outbuf_len);
        if (jret != JPEG_ERR_OK || outbuf_len <= 0) {
            ESP_LOGW("Album", "get_outbuf_len fail (%d): %s", jret, path.c_str());
            jpeg_dec_close(jpeg_dec); heap_caps_free(jpeg_buf); return false;
        }

        // Allocate 16-byte aligned output buffer (required by ESP32-S3 decoder)
        uint8_t* decode_buf = (uint8_t*)jpeg_calloc_align(outbuf_len, 16);
        if (!decode_buf) {
            ESP_LOGW("Album", "No mem for decode output (%d bytes)", outbuf_len);
            jpeg_dec_close(jpeg_dec); heap_caps_free(jpeg_buf); return false;
        }

        jpeg_io.outbuf = decode_buf;
        jret = jpeg_dec_process(jpeg_dec, &jpeg_io);
        jpeg_dec_close(jpeg_dec);
        heap_caps_free(jpeg_buf);

        if (jret != JPEG_ERR_OK) {
            ESP_LOGW("Album", "Decode fail (%d): %s", jret, path.c_str());
            jpeg_free_align(decode_buf);
            return false;
        }

        // Copy/letterbox scaled image into the 240x240 output buffer
        int out_w = target_w;
        int out_h = target_h;
        int draw_w = std::min(out_w, ALBUM_DISPLAY_W);
        int draw_h = std::min(out_h, ALBUM_DISPLAY_H);
        int x_off = (ALBUM_DISPLAY_W - draw_w) / 2;
        int y_off = (ALBUM_DISPLAY_H - draw_h) / 2;

        memset(out_buf, 0, ALBUM_DISPLAY_W * ALBUM_DISPLAY_H * 2);
        uint16_t* src = (uint16_t*)decode_buf;
        for (int y = 0; y < draw_h; y++) {
            memcpy(out_buf + (y_off + y) * ALBUM_DISPLAY_W + x_off,
                   src + y * out_w, draw_w * 2);
        }
        jpeg_free_align(decode_buf);

        ESP_LOGI("Album", "Decoded OK: %dx%d → %dx%d", img_w, img_h, out_w, out_h);
        return true;
    }

    void CreateAlbumSelection() {
        if (album_panel_) return;
        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        album_panel_ = lv_obj_create(screen);
        lv_obj_set_size(album_panel_, 240, 240);
        lv_obj_align(album_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(album_panel_, lv_color_hex(0x1a1a2e), 0);
        lv_obj_set_style_bg_grad_color(album_panel_, lv_color_hex(0x16213e), 0);
        lv_obj_set_style_bg_grad_dir(album_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_width(album_panel_, 0, 0);
        lv_obj_set_style_radius(album_panel_, 0, 0);
        lv_obj_set_style_pad_all(album_panel_, 0, 0);
        lv_obj_add_flag(album_panel_, LV_OBJ_FLAG_HIDDEN);

        album_title_label_ = lv_label_create(album_panel_);
        lv_obj_set_style_text_font(album_title_label_, GetTextFont(), 0);
        lv_obj_set_style_text_color(album_title_label_, lv_color_hex(0x27ae60), 0);
        lv_label_set_text(album_title_label_, LV_SYMBOL_IMAGE " Album \xe1\xba\xa3nh");
        lv_obj_align(album_title_label_, LV_ALIGN_TOP_MID, 0, 10);

        for (int i = 0; i < ALBUM_VISIBLE_ITEMS; i++) {
            album_items_[i] = lv_label_create(album_panel_);
            lv_obj_set_style_text_font(album_items_[i], GetTextFont(), 0);
            lv_obj_set_style_text_color(album_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(album_items_[i], 220);
            lv_obj_set_style_pad_left(album_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(album_items_[i], 5, 0);
            lv_label_set_long_mode(album_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(album_items_[i], "");
            lv_obj_align(album_items_[i], LV_ALIGN_TOP_LEFT, 5, 40 + i * 38);
        }

        // Hint at bottom
        lv_obj_t* hint = lv_label_create(album_panel_);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x555555), 0);
        lv_label_set_text(hint, "BOOT = ph\xc3\xa1t  |  gi\xe1\xbb\xaf = tho\xc3\xa1t");
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -4);

        esp_timer_create_args_t ta = {};
        ta.callback = [](void* arg) {
            static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg)->HideAlbumSelection();
        };
        ta.arg = this;
        ta.name = "album_sel_timeout";
        esp_timer_create(&ta, &album_selection_timeout_timer_);

        lvgl_port_unlock();
    }

    void ShowAlbumSelection() {
        ScanAlbumImages();
        if (album_image_list_.empty()) {
            GetDisplay()->ShowNotification("Khong co anh JPG");
            return;
        }
        if (!album_panel_) CreateAlbumSelection();
        if (!album_panel_) return;

        album_selection_mode_ = true;
        album_selected_index_ = 0;
        UpdateAlbumSelection();

        lvgl_port_lock(0);
        lv_obj_remove_flag(album_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();

        if (album_selection_timeout_timer_) {
            esp_timer_stop(album_selection_timeout_timer_);
            esp_timer_start_once(album_selection_timeout_timer_, 15000000); // 15s
        }
    }

    void UpdateAlbumSelection() {
        if (!album_panel_) return;
        int total = (int)album_image_list_.size();
        if (total == 0) return;

        int start = album_selected_index_ - ALBUM_VISIBLE_ITEMS / 2;
        if (start < 0) start = 0;
        if (start + ALBUM_VISIBLE_ITEMS > total) {
            start = total - ALBUM_VISIBLE_ITEMS;
            if (start < 0) start = 0;
        }

        lvgl_port_lock(0);
        char title[64];
        snprintf(title, sizeof(title), LV_SYMBOL_IMAGE " Album (%d/%d)",
                 album_selected_index_ + 1, total);
        lv_label_set_text(album_title_label_, title);

        for (int i = 0; i < ALBUM_VISIBLE_ITEMS; i++) {
            int idx = start + i;
            if (idx >= total) {
                lv_label_set_text(album_items_[i], "");
                lv_obj_set_style_bg_opa(album_items_[i], LV_OPA_0, 0);
                continue;
            }
            std::string path = album_image_list_[idx];
            size_t pos = path.find_last_of("/");
            std::string name = (pos != std::string::npos) ? path.substr(pos + 1) : path;
            size_t ext = name.find_last_of(".");
            if (ext != std::string::npos) name = name.substr(0, ext);
            char item[128];
            snprintf(item, sizeof(item), "%d. %s", idx + 1, SanitizeUtf8(name).c_str());
            lv_label_set_text(album_items_[i], item);

            if (idx == album_selected_index_) {
                lv_obj_set_style_bg_color(album_items_[i], lv_color_hex(0x27ae60), 0);
                lv_obj_set_style_bg_opa(album_items_[i], LV_OPA_50, 0);
                lv_obj_set_style_text_color(album_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(album_items_[i], 5, 0);
            } else {
                lv_obj_set_style_bg_opa(album_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(album_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        lvgl_port_unlock();

        if (album_selection_timeout_timer_) {
            esp_timer_stop(album_selection_timeout_timer_);
            esp_timer_start_once(album_selection_timeout_timer_, 15000000);
        }
    }

    void HideAlbumSelection() {
        album_selection_mode_ = false;
        if (album_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(album_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
        }
        if (album_selection_timeout_timer_) esp_timer_stop(album_selection_timeout_timer_);
    }

    void AlbumMoveUp() {
        if (!album_selection_mode_) return;
        album_selected_index_--;
        if (album_selected_index_ < 0)
            album_selected_index_ = (int)album_image_list_.size() - 1;
        UpdateAlbumSelection();
    }

    void AlbumMoveDown() {
        if (!album_selection_mode_) return;
        album_selected_index_++;
        if (album_selected_index_ >= (int)album_image_list_.size())
            album_selected_index_ = 0;
        UpdateAlbumSelection();
    }

    void AlbumSelectCurrent() {
        if (!album_selection_mode_) return;
        int start_idx = album_selected_index_;
        HideAlbumSelection();
        StartAlbumSlideshow(start_idx);
    }

    // Draw current decoded buffer to panel (call only when LVGL is stopped)
    void DrawAlbumBufferToPanel() {
        if (!album_decoded_buf_ || !album_dma_buf_ || !panel_) return;
        for (int y = 0; y < ALBUM_DISPLAY_H && !album_stop_requested_; y += ALBUM_DMA_ROWS) {
            int h = std::min(ALBUM_DMA_ROWS, ALBUM_DISPLAY_H - y);
            memcpy(album_dma_buf_,
                   album_decoded_buf_ + y * ALBUM_DISPLAY_W,
                   (size_t)ALBUM_DISPLAY_W * h * 2);
            esp_lcd_panel_draw_bitmap(panel_, 0, y, ALBUM_DISPLAY_W, y + h, album_dma_buf_);
        }
    }

    // Navigate to next/prev image — can be called from button handlers or web API
    void AlbumNextImage() {
        if (!album_slideshow_mode_ || album_image_list_.empty()) return;
        int total = (int)album_image_list_.size();
        for (int attempt = 0; attempt < total; attempt++) {
            album_slideshow_index_ = (album_slideshow_index_ + 1) % total;
            if (DecodeJpegToBuffer(album_image_list_[album_slideshow_index_], album_decoded_buf_)) {
                DrawAlbumBufferToPanel();
                return;
            }
            ESP_LOGW("Album", "AlbumNext skip: %s", album_image_list_[album_slideshow_index_].c_str());
        }
    }

    void AlbumPrevImage() {
        if (!album_slideshow_mode_ || album_image_list_.empty()) return;
        int total = (int)album_image_list_.size();
        for (int attempt = 0; attempt < total; attempt++) {
            album_slideshow_index_ = (album_slideshow_index_ - 1 + total) % total;
            if (DecodeJpegToBuffer(album_image_list_[album_slideshow_index_], album_decoded_buf_)) {
                DrawAlbumBufferToPanel();
                return;
            }
            ESP_LOGW("Album", "AlbumPrev skip: %s", album_image_list_[album_slideshow_index_].c_str());
        }
    }

    void AlbumGotoImage(int idx) {
        if (!album_slideshow_mode_ || album_image_list_.empty()) return;
        int total = (int)album_image_list_.size();
        album_slideshow_index_ = ((idx % total) + total) % total;
        if (DecodeJpegToBuffer(album_image_list_[album_slideshow_index_], album_decoded_buf_)) {
            DrawAlbumBufferToPanel();
        }
    }

    // Slideshow task — LVGL is stopped during slideshow, so direct panel writes are safe
    static void AlbumSlideshowTaskFn(void* arg) {
        auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);

        // Allocate buffers
        self->album_decoded_buf_ = (uint16_t*)heap_caps_malloc(
            (size_t)self->ALBUM_DISPLAY_W * self->ALBUM_DISPLAY_H * 2, MALLOC_CAP_SPIRAM);
        self->album_dma_buf_ = (uint16_t*)heap_caps_malloc(
            (size_t)self->ALBUM_DISPLAY_W * self->ALBUM_DMA_ROWS * 2,
            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

        if (!self->album_decoded_buf_ || !self->album_dma_buf_) {
            ESP_LOGE("Album", "Buffer alloc failed");
            if (self->album_decoded_buf_) { heap_caps_free(self->album_decoded_buf_); self->album_decoded_buf_ = nullptr; }
            if (self->album_dma_buf_)     { heap_caps_free(self->album_dma_buf_);     self->album_dma_buf_ = nullptr; }
            self->album_slideshow_mode_ = false;
            self->album_task_handle_ = nullptr;
            vTaskDelete(nullptr);
            return;
        }

        memset(self->album_decoded_buf_, 0, (size_t)self->ALBUM_DISPLAY_W * self->ALBUM_DISPLAY_H * 2);

        // Load and draw the initial image
        {
            int total = (int)self->album_image_list_.size();
            bool loaded = false;
            for (int attempt = 0; attempt < total && !self->album_stop_requested_; attempt++) {
                int idx = self->album_slideshow_index_;
                if (self->DecodeJpegToBuffer(self->album_image_list_[idx], self->album_decoded_buf_)) {
                    self->DrawAlbumBufferToPanel();
                    loaded = true;
                    break;
                }
                ESP_LOGW("Album", "Skip initial: %s", self->album_image_list_[idx].c_str());
                self->album_slideshow_index_ = (idx + 1) % total;
            }
            if (!loaded) {
                ESP_LOGE("Album", "No valid images");
            }
        }

        int64_t last_advance = esp_timer_get_time() / 1000;

        while (!self->album_stop_requested_) {
            // Auto-advance only when web-triggered (album_auto_advance_ == true)
            if (self->album_auto_advance_) {
                int64_t now_ms = esp_timer_get_time() / 1000;
                if ((now_ms - last_advance) >= self->album_slide_interval_ms_) {
                    last_advance = now_ms;
                    int total = (int)self->album_image_list_.size();
                    for (int attempt = 0; attempt < total && !self->album_stop_requested_; attempt++) {
                        int idx = self->album_slideshow_index_;
                        bool ok = self->DecodeJpegToBuffer(self->album_image_list_[idx],
                                                           self->album_decoded_buf_);
                        self->album_slideshow_index_ = (idx + 1) % total;
                        if (ok) {
                            self->DrawAlbumBufferToPanel();
                            break;
                        }
                        ESP_LOGW("Album", "Skip auto-advance: %s",
                                 self->album_image_list_[idx].c_str());
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(200));
        }

        // Cleanup
        if (self->album_decoded_buf_) { heap_caps_free(self->album_decoded_buf_); self->album_decoded_buf_ = nullptr; }
        if (self->album_dma_buf_)     { heap_caps_free(self->album_dma_buf_);     self->album_dma_buf_ = nullptr; }
        self->album_slideshow_mode_ = false;
        self->album_task_handle_ = nullptr;
        vTaskDelete(nullptr);
    }

    void StartAlbumSlideshow(int start_idx) {
        if (album_slideshow_mode_) StopAlbumSlideshow();
        if (album_image_list_.empty()) return;

        album_slideshow_index_ = start_idx;
        album_stop_requested_ = false;
        album_slideshow_mode_ = true;

        // Stop LVGL timer task entirely — prevents LVGL from calling flush_cb
        // and overwriting our direct panel writes during slideshow
        lvgl_port_stop();

        xTaskCreateWithCaps(AlbumSlideshowTaskFn, "album_slide", 8192, this, 5, &album_task_handle_, MALLOC_CAP_SPIRAM);
    }

    void StopAlbumSlideshow() {
        if (!album_slideshow_mode_ && !album_task_handle_) return;
        album_stop_requested_ = true;
        // Wait for task to exit (up to 3s)
        for (int i = 0; i < 300 && album_task_handle_ != nullptr; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        album_slideshow_mode_ = false;
        album_auto_advance_ = false;
        // Resume LVGL timer task and force a full screen redraw
        lvgl_port_resume();
        lvgl_port_lock(0);
        lv_obj_invalidate(lv_screen_active());
        lvgl_port_unlock();
    }

    // ===== Delete File Confirm Dialog =====
    void ShowDeleteConfirm(bool is_video, int index, bool is_album = false) {
        delete_confirm_is_video_ = is_video;
        delete_confirm_is_album_ = is_album;
        delete_confirm_index_    = index;
        delete_confirm_mode_     = true;

        // Get filename for display
        std::string path;
        if (is_album) {
            if (index >= 0 && index < (int)album_image_list_.size())
                path = album_image_list_[index];
        } else if (is_video && minitv_player_) {
            path = minitv_player_->GetVideoPath(index);
        } else if (!is_video && mp3_player_) {
            path = mp3_player_->GetPlaylistEntry(index);
        }
        std::string name = path;
        size_t pos = name.find_last_of('/');
        if (pos != std::string::npos) name = name.substr(pos + 1);
        // Trim extension
        size_t ext = name.find_last_of('.');
        if (ext != std::string::npos) name = name.substr(0, ext);

        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        if (!delete_confirm_panel_) {
            // Create auto-hide timer (once)
            if (!delete_confirm_timer_) {
                esp_timer_create_args_t t = {};
                t.callback = [](void* arg) {
                    auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
                    self->HideDeleteConfirm();
                };
                t.arg  = this;
                t.name = "delete_confirm_timeout";
                esp_timer_create(&t, &delete_confirm_timer_);
            }

            // Create overlay once
            delete_confirm_panel_ = lv_obj_create(screen);
            lv_obj_set_size(delete_confirm_panel_, 226, 116);
            lv_obj_align(delete_confirm_panel_, LV_ALIGN_CENTER, 0, 0);
            lv_obj_set_style_bg_color(delete_confirm_panel_, lv_color_hex(0x1a0a0a), 0);
            lv_obj_set_style_bg_opa(delete_confirm_panel_, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(delete_confirm_panel_, lv_color_hex(0xe74c3c), 0);
            lv_obj_set_style_border_width(delete_confirm_panel_, 2, 0);
            lv_obj_set_style_radius(delete_confirm_panel_, 8, 0);
            lv_obj_set_style_pad_all(delete_confirm_panel_, 10, 0);

            // Title — dùng font_vietnamese_16 để hiện chữ có dấu đúng
            lv_obj_t* title = lv_label_create(delete_confirm_panel_);
            lv_obj_set_style_text_font(title, &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(title, lv_color_hex(0xe74c3c), 0);
            lv_label_set_text(title, LV_SYMBOL_TRASH " X\xc3\xb3" "a file n\xc3\xa0y?");
            lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

            // Filename label — cố định y tránh overlap
            delete_confirm_filename_label_ = lv_label_create(delete_confirm_panel_);
            lv_obj_set_style_text_font(delete_confirm_filename_label_, &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(delete_confirm_filename_label_, lv_color_hex(0xffffff), 0);
            lv_obj_set_width(delete_confirm_filename_label_, 196);
            lv_obj_set_height(delete_confirm_filename_label_, 22);
            lv_label_set_long_mode(delete_confirm_filename_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_obj_align(delete_confirm_filename_label_, LV_ALIGN_TOP_MID, 0, 26);

            // Hint line — cố định y từ top, không dùng BOTTOM_MID
            lv_obj_t* hint = lv_label_create(delete_confirm_panel_);
            lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(hint, lv_color_hex(0x888888), 0);
            lv_label_set_text(hint, "BOOT = x\xc3\xa1" "c nh\xe1\xba\xadn  |  Vol- = h\xe1\xbb\xa7y");
            lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 54);
        }

        // Update filename
        lv_label_set_text(delete_confirm_filename_label_, SanitizeUtf8(name).c_str());
        lv_obj_remove_flag(delete_confirm_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(delete_confirm_panel_);
        lvgl_port_unlock();

        // Auto-hide after 5 seconds
        if (delete_confirm_timer_) {
            esp_timer_stop(delete_confirm_timer_);
            esp_timer_start_once(delete_confirm_timer_, 5000000);
        }

    }

    void HideDeleteConfirm() {
        if (!delete_confirm_mode_) return;
        delete_confirm_mode_ = false;
        if (delete_confirm_timer_) esp_timer_stop(delete_confirm_timer_);
        if (delete_confirm_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(delete_confirm_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
        }
    }

    void ExecuteDeleteConfirm() {
        if (!delete_confirm_mode_) return;

        bool is_video = delete_confirm_is_video_;
        bool is_album = delete_confirm_is_album_;
        int  idx      = delete_confirm_index_;
        HideDeleteConfirm();

        std::string path;
        if (is_album) {
            // Delete album image
            if (idx >= 0 && idx < (int)album_image_list_.size()) {
                path = album_image_list_[idx];
                if (!path.empty()) unlink(path.c_str());
                // Rescan and refresh
                ScanAlbumImages();
                int new_size = (int)album_image_list_.size();
                if (new_size > 0) {
                    if (album_selected_index_ >= new_size) album_selected_index_ = new_size - 1;
                    UpdateAlbumSelection();
                    GetDisplay()->ShowNotification("Xo\xc3\xa1 xong!");
                } else {
                    HideAlbumSelection();
                    GetDisplay()->ShowNotification("Kh\xc3\xb4ng c\xc3\xb2n \xe1\xba\xa3nh");
                }
            }
        } else if (is_video && minitv_player_) {
            path = minitv_player_->GetVideoPath(idx);
            std::string audio = minitv_player_->GetAudioPath(idx);
            // Stop if this track is playing
            if (minitv_player_->GetCurrentIndex() == idx &&
                minitv_player_->GetState() != MiniTvState::STOPPED) {
                StopVideoMode();
            }
            // Delete files
            if (!path.empty())  unlink(path.c_str());
            if (!audio.empty()) unlink(audio.c_str());

            // Rescan and refresh selection
            minitv_player_->ClearPlaylist();
            minitv_player_->ScanDirectory(std::string(SDCARD_MOUNT_POINT));
            int new_size = minitv_player_->GetPlaylistSize();
            if (new_size > 0) {
                if (video_selected_index_ >= new_size) video_selected_index_ = new_size - 1;
                UpdateVideoSelection();
                GetDisplay()->ShowNotification("Xo\xc3\xa1 xong!");
            } else {
                HideVideoSelection();
                GetDisplay()->ShowNotification("Kh\xc3\xb4ng c\xc3\xb2n video");
            }
        } else if (!is_video && mp3_player_) {
            path = mp3_player_->GetPlaylistEntry(idx);
            // Stop if this track is playing
            if (mp3_player_->GetCurrentIndex() == idx &&
                mp3_player_->GetState() != Mp3PlayerState::STOPPED) {
                mp3_player_->Stop();
            }
            // Delete file
            if (!path.empty()) unlink(path.c_str());

            // Rescan and refresh selection
            mp3_player_->ClearPlaylist();
            mp3_player_->ScanDirectory(SDCARD_MOUNT_POINT);
            int new_size = mp3_player_->GetPlaylistSize();
            if (new_size > 0) {
                if (playlist_selected_index_ >= new_size) playlist_selected_index_ = new_size - 1;
                UpdatePlaylistSelection();
                GetDisplay()->ShowNotification("Xo\xc3\xa1 xong!");
            } else {
                HidePlaylistSelection();
                GetDisplay()->ShowNotification("Kh\xc3\xb4ng c\xc3\xb2n b\xc3\xa0i");
            }
        }

        ESP_LOGI(TAG, "Deleted file: %s", path.c_str());
    }
    void CreateRadioSelectionPanel() {
        if (radio_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        radio_panel_ = lv_obj_create(screen);
        lv_obj_set_size(radio_panel_, 240, 240);
        lv_obj_align(radio_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(radio_panel_, lv_color_hex(0x0a1628), 0);
        lv_obj_set_style_bg_grad_color(radio_panel_, lv_color_hex(0x1a0a2e), 0);
        lv_obj_set_style_bg_grad_dir(radio_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(radio_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(radio_panel_, 0, 0);
        lv_obj_set_style_radius(radio_panel_, 0, 0);
        lv_obj_set_style_pad_all(radio_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(radio_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(radio_panel_, LV_OBJ_FLAG_HIDDEN);
        
        // Title
        radio_title_label_ = lv_label_create(radio_panel_);
        lv_obj_set_style_text_font(radio_title_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(radio_title_label_, lv_color_hex(0x00ff88), 0);
        lv_label_set_text(radio_title_label_, LV_SYMBOL_AUDIO " \xc4\x90\xc3\xa0i ph\xc3\xa1t thanh");
        lv_obj_align(radio_title_label_, LV_ALIGN_TOP_MID, 0, 8);
        
        // Decorative line
        lv_obj_t* line = lv_obj_create(radio_panel_);
        lv_obj_set_size(line, 200, 2);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 28);
        lv_obj_set_style_bg_color(line, lv_color_hex(0x00ff88), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_60, 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_radius(line, 1, 0);
        
        // Station items
        for (int i = 0; i < RADIO_VISIBLE_ITEMS; i++) {
            radio_station_items_[i] = lv_label_create(radio_panel_);
            lv_obj_set_style_text_font(radio_station_items_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(radio_station_items_[i], 220);
            lv_obj_set_style_pad_left(radio_station_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(radio_station_items_[i], 6, 0);
            lv_label_set_long_mode(radio_station_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(radio_station_items_[i], "");
            lv_obj_set_style_text_line_space(radio_station_items_[i], 4, 0);
            lv_obj_align(radio_station_items_[i], LV_ALIGN_TOP_LEFT, 5, 36 + i * 40);
        }
        
        // Hint at bottom
        lv_obj_t* hint = lv_label_create(radio_panel_);
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | BOOT = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        
        // Auto-hide timer (15 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideRadioSelection();
        };
        timer_args.arg = this;
        timer_args.name = "radio_sel_timeout";
        esp_timer_create(&timer_args, &radio_selection_timer_);
        
        lvgl_port_unlock();
    }

    void ShowRadioSelection() {
        if (!radio_panel_) {
            CreateRadioSelectionPanel();
        }
        if (!radio_panel_) return;
        
        radio_selection_mode_ = true;
        int cur = RadioPlayer_GetCurrentStation();
        radio_selected_index_ = (cur >= 0) ? cur : 0;
        
        UpdateRadioSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(radio_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide music panel while selecting
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        
        esp_timer_stop(radio_selection_timer_);
        esp_timer_start_once(radio_selection_timer_, 15000000);  // 15 seconds
    }

    void UpdateRadioSelection() {
        if (!radio_panel_) return;
        
        int count = RadioPlayer_GetStationCount();
        if (count == 0) return;
        
        int start = radio_selected_index_ - RADIO_VISIBLE_ITEMS / 2;
        if (start < 0) start = 0;
        if (start + RADIO_VISIBLE_ITEMS > count) {
            start = count - RADIO_VISIBLE_ITEMS;
            if (start < 0) start = 0;
        }
        
        lvgl_port_lock(0);
        
        char title[64];
        int cur_playing = RadioPlayer_GetCurrentStation();
        snprintf(title, sizeof(title), LV_SYMBOL_AUDIO " Radio (%d/%d)", 
                 radio_selected_index_ + 1, count);
        lv_label_set_text(radio_title_label_, title);
        
        for (int i = 0; i < RADIO_VISIBLE_ITEMS; i++) {
            int idx = start + i;
            if (idx >= count) {
                lv_label_set_text(radio_station_items_[i], "");
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_0, 0);
                continue;
            }
            
            const char* name = RadioPlayer_GetStationName(idx);
            char item_text[128];
            if (idx == cur_playing && RadioPlayer_GetState() >= 1) {
                snprintf(item_text, sizeof(item_text), LV_SYMBOL_PLAY " %s", name);
            } else {
                snprintf(item_text, sizeof(item_text), "%d. %s", idx + 1, name);
            }
            lv_label_set_text(radio_station_items_[i], item_text);
            
            if (idx == radio_selected_index_) {
                lv_obj_set_style_bg_color(radio_station_items_[i], lv_color_hex(0x00ff88), 0);
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_40, 0);
                lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(radio_station_items_[i], 5, 0);
            } else if (idx == cur_playing && RadioPlayer_GetState() >= 1) {
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_20, 0);
                lv_obj_set_style_bg_color(radio_station_items_[i], lv_color_hex(0xff6b6b), 0);
                lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xff6b6b), 0);
            } else {
                lv_obj_set_style_bg_opa(radio_station_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(radio_station_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        
        lvgl_port_unlock();
        
        esp_timer_stop(radio_selection_timer_);
        esp_timer_start_once(radio_selection_timer_, 15000000);
    }

    void HideRadioSelection() {
        radio_selection_mode_ = false;
        if (radio_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(radio_panel_, LV_OBJ_FLAG_HIDDEN);
            // Show music panel if radio/music playing
            if (music_panel_ && (radio_mode_ || music_mode_)) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
        if (radio_selection_timer_) esp_timer_stop(radio_selection_timer_);
    }

    void RadioSelectionMoveUp() {
        if (!radio_selection_mode_) return;
        radio_selected_index_--;
        if (radio_selected_index_ < 0) radio_selected_index_ = RadioPlayer_GetStationCount() - 1;
        UpdateRadioSelection();
    }

    void RadioSelectionMoveDown() {
        if (!radio_selection_mode_) return;
        radio_selected_index_++;
        if (radio_selected_index_ >= RadioPlayer_GetStationCount()) radio_selected_index_ = 0;
        UpdateRadioSelection();
    }

    void RadioSelectionConfirm() {
        if (!radio_selection_mode_) return;
        int idx = radio_selected_index_;
        HideRadioSelection();
        StartRadio(idx);
    }

    // ===== Video Selection UI =====
    void CreateVideoSelectionPanel() {
        if (video_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        video_panel_ = lv_obj_create(screen);
        lv_obj_set_size(video_panel_, 240, 240);
        lv_obj_align(video_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(video_panel_, lv_color_hex(0x0a0a28), 0);
        lv_obj_set_style_bg_grad_color(video_panel_, lv_color_hex(0x1a0a2e), 0);
        lv_obj_set_style_bg_grad_dir(video_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(video_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(video_panel_, 0, 0);
        lv_obj_set_style_radius(video_panel_, 0, 0);
        lv_obj_set_style_pad_all(video_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(video_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(video_panel_, LV_OBJ_FLAG_HIDDEN);
        
        video_title_label_ = lv_label_create(video_panel_);
        lv_obj_set_style_text_font(video_title_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(video_title_label_, lv_color_hex(0x9b59b6), 0);
        lv_label_set_text(video_title_label_, LV_SYMBOL_VIDEO " Video");
        lv_obj_align(video_title_label_, LV_ALIGN_TOP_MID, 0, 8);
        
        lv_obj_t* line = lv_obj_create(video_panel_);
        lv_obj_set_size(line, 200, 2);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 28);
        lv_obj_set_style_bg_color(line, lv_color_hex(0x9b59b6), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_60, 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_radius(line, 1, 0);
        
        for (int i = 0; i < VIDEO_VISIBLE_ITEMS; i++) {
            video_items_[i] = lv_label_create(video_panel_);
            lv_obj_set_style_text_font(video_items_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(video_items_[i], 220);
            lv_obj_set_style_pad_left(video_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(video_items_[i], 6, 0);
            lv_label_set_long_mode(video_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(video_items_[i], "");
            lv_obj_set_style_text_line_space(video_items_[i], 4, 0);
            lv_obj_align(video_items_[i], LV_ALIGN_TOP_LEFT, 5, 36 + i * 40);
        }
        
        lv_obj_t* hint = lv_label_create(video_panel_);
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | BOOT = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideVideoSelection();
        };
        timer_args.arg = this;
        timer_args.name = "video_sel_timeout";
        esp_timer_create(&timer_args, &video_selection_timer_);
        
        lvgl_port_unlock();
    }

    void ShowVideoSelection() {
        // Ensure player exists and has scanned
        if (!minitv_player_) {
            minitv_player_ = new MiniTvPlayer(panel_, GetAudioCodec(), 240, 240);
            minitv_player_->SetRepeatMode(MiniTvRepeatMode::REPEAT_ALL);
            minitv_player_->OnDisplayAcquire([]() {
                lvgl_port_stop();
            });
            minitv_player_->OnDisplayRelease([]() {
                lvgl_port_resume();
                lvgl_port_lock(0);
                lv_obj_invalidate(lv_screen_active());
                lvgl_port_unlock();
            });
            minitv_player_->OnPlaybackFinished([this]() {
                ESP_LOGI(TAG, "Video playback finished");
                StopVideoMode();
            });
            minitv_player_->OnTrackChanged([this](const std::string& name) {
                ESP_LOGI(TAG, "Video track: %s", name.c_str());
            });
            minitv_player_->OnError([this](const std::string& err) {
                ESP_LOGE(TAG, "Video error: %s", err.c_str());
                StopVideoMode();
            });
        }
        if (minitv_player_->GetPlaylistSize() == 0) {
            minitv_player_->ScanDirectory(std::string(SDCARD_MOUNT_POINT));
        }
        if (minitv_player_->GetPlaylistSize() == 0) {
            GetDisplay()->ShowNotification("Can file .mjpeg");
            return;
        }

        if (!video_panel_) CreateVideoSelectionPanel();
        if (!video_panel_) return;
        
        video_selection_mode_ = true;
        int cur = minitv_player_->GetCurrentIndex();
        video_selected_index_ = (cur >= 0) ? cur : 0;
        
        UpdateVideoSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(video_panel_, LV_OBJ_FLAG_HIDDEN);
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
    }

    void UpdateVideoSelection() {
        if (!video_panel_ || !minitv_player_) return;
        
        int count = minitv_player_->GetPlaylistSize();
        if (count == 0) return;
        
        int start = video_selected_index_ - VIDEO_VISIBLE_ITEMS / 2;
        if (start < 0) start = 0;
        if (start + VIDEO_VISIBLE_ITEMS > count) {
            start = count - VIDEO_VISIBLE_ITEMS;
            if (start < 0) start = 0;
        }
        
        lvgl_port_lock(0);
        
        char title[64];
        int cur_playing = minitv_player_->GetCurrentIndex();
        snprintf(title, sizeof(title), LV_SYMBOL_VIDEO " Video (%d/%d)", 
                 video_selected_index_ + 1, count);
        lv_label_set_text(video_title_label_, title);
        
        for (int i = 0; i < VIDEO_VISIBLE_ITEMS; i++) {
            int idx = start + i;
            if (idx >= count) {
                lv_label_set_text(video_items_[i], "");
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_0, 0);
                continue;
            }
            
            std::string name = minitv_player_->GetVideoName(idx);
            char item_text[128];
            if (idx == cur_playing && minitv_player_->GetState() == MiniTvState::PLAYING) {
                snprintf(item_text, sizeof(item_text), LV_SYMBOL_PLAY " %s", name.c_str());
            } else {
                snprintf(item_text, sizeof(item_text), "%d. %s", idx + 1, name.c_str());
            }
            lv_label_set_text(video_items_[i], item_text);
            
            if (idx == video_selected_index_) {
                lv_obj_set_style_bg_color(video_items_[i], lv_color_hex(0x9b59b6), 0);
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_40, 0);
                lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(video_items_[i], 5, 0);
            } else if (idx == cur_playing && minitv_player_->GetState() == MiniTvState::PLAYING) {
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_20, 0);
                lv_obj_set_style_bg_color(video_items_[i], lv_color_hex(0xff6b6b), 0);
                lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xff6b6b), 0);
            } else {
                lv_obj_set_style_bg_opa(video_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(video_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }
        
        lvgl_port_unlock();
        
    }

    void HideVideoSelection() {
        if (delete_confirm_mode_) return;

        video_selection_mode_ = false;
        HideDeleteConfirm();  // cancel any pending delete confirm
        if (video_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(video_panel_, LV_OBJ_FLAG_HIDDEN);
            if (music_panel_ && (minitv_mode_ || music_mode_)) {
                lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lvgl_port_unlock();
        }
    }

    void VideoSelectionMoveUp() {
        if (!video_selection_mode_) return;
        video_selected_index_--;
        if (video_selected_index_ < 0) video_selected_index_ = minitv_player_->GetPlaylistSize() - 1;
        UpdateVideoSelection();
    }

    void VideoSelectionMoveDown() {
        if (!video_selection_mode_) return;
        video_selected_index_++;
        if (video_selected_index_ >= minitv_player_->GetPlaylistSize()) video_selected_index_ = 0;
        UpdateVideoSelection();
    }

    void VideoSelectionConfirm() {
        if (!video_selection_mode_) return;
        int idx = video_selected_index_;
        HideVideoSelection();
        PlayVideoAt(idx);
    }

    void PlayVideoAt(int index) {
        if (!minitv_player_ || index < 0 || index >= minitv_player_->GetPlaylistSize()) return;
        
        // Enter video mode if not already
        if (!minitv_mode_) {
            if (music_mode_) StopMusicMode();
            if (radio_mode_) StopRadio();
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_) ExitWalkieMode();
#endif
            StreamPlayer_Stop();

            minitv_mode_ = true;
            auto& app = Application::GetInstance();
            app.GetAudioService().EnableWakeWordDetection(false);
            app.GetAudioService().SuspendPowerManagement();
            power_save_timer_->SetEnabled(false);

            ESP_LOGI(TAG, "Video: isolated mode (wake_word=OFF, power_mgmt=OFF, MQTT=alive)");
        }
        
        minitv_player_->PlayAt(index);
        ESP_LOGI(TAG, "Video playing: %s", minitv_player_->GetVideoName(index).c_str());
    }

    struct RadioStartParams {
        XINGZHI_CUBE_1_54TFT_WIFI* self;
        int station;
    };

    void StartRadio(int station_index = 0) {
        // Defer to a FreeRTOS task — button callbacks run on esp_timer task
        // which has limited stack and cannot create std::thread safely
        auto* params = new RadioStartParams{this, station_index};
        
        // Allocate task stack from PSRAM (internal SRAM is too low)
        // Use static vars so we can free on next call (vTaskDelete doesn't free static task memory)
        static StackType_t* s_radio_stack = nullptr;
        static StaticTask_t* s_radio_tcb = nullptr;
        if (s_radio_stack) { heap_caps_free(s_radio_stack); s_radio_stack = nullptr; }
        if (s_radio_tcb) { heap_caps_free(s_radio_tcb); s_radio_tcb = nullptr; }
        
        const size_t RADIO_START_STACK = 4096;
        s_radio_stack = (StackType_t*)heap_caps_malloc(RADIO_START_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_radio_tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_radio_stack || !s_radio_tcb) {
            ESP_LOGE(TAG, "StartRadio: failed to alloc PSRAM stack");
            if (s_radio_stack) { heap_caps_free(s_radio_stack); s_radio_stack = nullptr; }
            if (s_radio_tcb) { heap_caps_free(s_radio_tcb); s_radio_tcb = nullptr; }
            delete params;
            return;
        }
        
        xTaskCreateStaticPinnedToCore([](void* arg) {
            auto* p = static_cast<RadioStartParams*>(arg);
            auto* self = p->self;
            int station = p->station;
            delete p;

            // Stop other modes
            if (self->music_mode_) self->StopMusicMode();
            if (self->minitv_mode_) self->StopVideoMode();
            if (self->stream_mode_) self->StopStreamMode();
            StreamPlayer_Stop();
            
            // Force AI back to idle before starting radio
            {
                auto& app2 = Application::GetInstance();
                auto state = app2.GetDeviceState();
                if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
                    ESP_LOGI(TAG, "Radio: stopping AI chat → idle");
                    app2.ToggleChatState();
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
            }
            
            self->radio_mode_ = true;
            self->radio_start_time_ = esp_timer_get_time();
            
            auto& app = Application::GetInstance();
            app.GetAudioService().EnableWakeWordDetection(false);
            app.GetAudioService().SuspendPowerManagement();
            self->power_save_timer_->SetEnabled(false);
            esp_wifi_set_ps(WIFI_PS_NONE);  // Disable WiFi power save for stable streaming
            ESP_LOGI(TAG, "Radio: isolated mode (wake_word=OFF, power_mgmt=OFF, wifi_ps=NONE)");
            
            if (!RadioPlayer_PlayStation(station)) {
                ESP_LOGE(TAG, "Radio: failed to start, restoring services");
                self->radio_mode_ = false;
                self->power_save_timer_->SetEnabled(true);
                app.GetAudioService().ResumePowerManagement();
                app.GetAudioService().EnableWakeWordDetection(true);
                self->GetDisplay()->ShowNotification("Radio: Loi!");
            } else {
                const char* name = RadioPlayer_GetStationName(station);
                self->GetDisplay()->ShowNotification(std::string("Radio: ") + name);
                ESP_LOGI(TAG, "Radio started: %s", name);
            }
            
            vTaskDelete(nullptr);
        }, "start_radio", RADIO_START_STACK, params, 5, s_radio_stack, s_radio_tcb, tskNO_AFFINITY);
    }

    void StopRadio() {
        if (!radio_mode_) return;
        radio_mode_ = false;
        radio_ui_layout_done_ = false;
        radio_last_state_ = -1;
        radio_last_station_ = -1;
        RadioPlayer_Stop();
        
        auto& app = Application::GetInstance();
        
        // === Restore all system services ===
        // 1. Re-enable power save timer
        power_save_timer_->SetEnabled(true);
        
        // 2. Restore WiFi power save
        esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
        
        // 2. Resume AudioService power management
        app.GetAudioService().ResumePowerManagement();
        
        // 3. Re-enable wake word detection
        app.GetAudioService().EnableWakeWordDetection(true);
        
        ESP_LOGI(TAG, "Radio stopped, all services restored");
        
        GetDisplay()->ShowNotification("Radio OFF");
    }

    // ===== Video Mode (MiniTV Player) =====
    void StartVideoMode() {
        // Show video selection list instead of auto-playing
        ShowVideoSelection();
    }

    void StopVideoMode() {
        // Always close the selection UI if open
        if (video_selection_mode_) HideVideoSelection();

        if (!minitv_mode_) return;
        minitv_mode_ = false;

        // minitv_player_->Stop() blocks (vTaskDelay) waiting for tasks to finish.
        // Button callbacks run on esp_timer task — must NOT block.
        // Defer the stop to a short-lived task.
        if (minitv_player_) {
            struct StopCtx {
                MiniTvPlayer* player;
                XINGZHI_CUBE_1_54TFT_WIFI* self;
            };
            auto* ctx = new StopCtx{minitv_player_, this};
            xTaskCreateWithCaps([](void* arg) {
                auto* c = static_cast<StopCtx*>(arg);
                c->player->Stop();

                auto& app = Application::GetInstance();
                c->self->power_save_timer_->SetEnabled(true);
                app.GetAudioService().ResumePowerManagement();
                app.GetAudioService().EnableWakeWordDetection(true);

                ESP_LOGI(TAG, "Video stopped, all services restored");
                c->self->GetDisplay()->ShowNotification("Video OFF");
                delete c;
                vTaskDeleteWithCaps(nullptr);
            }, "stop_video", 3072, ctx, 5, nullptr, MALLOC_CAP_SPIRAM);
        } else {
            auto& app = Application::GetInstance();
            power_save_timer_->SetEnabled(true);
            app.GetAudioService().ResumePowerManagement();
            app.GetAudioService().EnableWakeWordDetection(true);
            ESP_LOGI(TAG, "Video stopped, all services restored");
            GetDisplay()->ShowNotification("Video OFF");
        }
    }

    // ===== Stream Mode (HTTP streaming video) =====

    void StopStreamMode() {
        if (!stream_mode_) return;
        // IMPORTANT: Do NOT set stream_mode_ = false here yet.
        // VideoTask holds lvgl_port_lock() for the entire playback. Setting stream_mode_
        // false immediately would unblock button handlers that call LVGL (ShowVolumePopup,
        // ShowAppMenu, etc.) — they would deadlock trying to acquire the LVGL lock while
        // VideoTask still holds it. We clear stream_mode_ only after Stop() returns, which
        // guarantees VideoTask has called on_display_release_() and released the LVGL lock.

        if (stream_minitv_ && stream_minitv_->IsPlaying()) {
            struct StopCtx {
                StreamMiniTv* player;
                XINGZHI_CUBE_1_54TFT_WIFI* self;
            };
            auto* ctx = new StopCtx{stream_minitv_, this};
            // Keep stream_mode_ = true while VideoTask still holds lvgl_port_lock().
            // Button handlers that check stream_mode_ will keep suppressing LVGL calls
            // (e.g. ShowVolumePopup) until the lock is actually released by VideoTask.
            xTaskCreateWithCaps([](void* arg) {
                auto* c = static_cast<StopCtx*>(arg);
                c->player->Stop();  // blocks until VideoTask releases LVGL lock

                // NOW safe to clear stream_mode_ — LVGL is unlocked
                c->self->stream_mode_ = false;

                auto& app = Application::GetInstance();
                c->self->power_save_timer_->SetEnabled(true);
                esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
                app.GetAudioService().ResumePowerManagement();
                app.GetAudioService().EnableWakeWordDetection(true);

                // Reconnect WebSocket/MQTT after stream freed network resources
                app.ReinitializeProtocol();

                ESP_LOGI(TAG, "Stream stopped, protocol + services restored");
                c->self->GetDisplay()->ShowNotification("Stream OFF");
                delete c;
                vTaskDeleteWithCaps(nullptr);
            }, "stop_stream", 4096, ctx, 5, nullptr, MALLOC_CAP_SPIRAM);
        } else {
            // Not playing (e.g. still in selection UI) — safe to clear immediately
            stream_mode_ = false;
            auto& app = Application::GetInstance();
            power_save_timer_->SetEnabled(true);
            esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
            app.GetAudioService().ResumePowerManagement();
            app.GetAudioService().EnableWakeWordDetection(true);

            // Reconnect WebSocket/MQTT
            app.ReinitializeProtocol();

            ESP_LOGI(TAG, "Stream stopped, all services restored");
            GetDisplay()->ShowNotification("Stream OFF");
        }
    }

    // ===== Stream Channel Selection UI =====
    void CreateStreamSelectionPanel() {
        if (stream_panel_) return;

        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        stream_panel_ = lv_obj_create(screen);
        lv_obj_set_size(stream_panel_, 240, 240);
        lv_obj_align(stream_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(stream_panel_, lv_color_hex(0x0a1a28), 0);
        lv_obj_set_style_bg_grad_color(stream_panel_, lv_color_hex(0x0a2e1a), 0);
        lv_obj_set_style_bg_grad_dir(stream_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(stream_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(stream_panel_, 0, 0);
        lv_obj_set_style_radius(stream_panel_, 0, 0);
        lv_obj_set_style_pad_all(stream_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(stream_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(stream_panel_, LV_OBJ_FLAG_HIDDEN);

        // Title
        stream_title_label_ = lv_label_create(stream_panel_);
        lv_obj_set_style_text_font(stream_title_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(stream_title_label_, lv_color_hex(0x1abc9c), 0);
        lv_label_set_text(stream_title_label_, LV_SYMBOL_DOWNLOAD " Stream");
        lv_obj_align(stream_title_label_, LV_ALIGN_TOP_MID, 0, 8);

        // Decorative line
        lv_obj_t* line = lv_obj_create(stream_panel_);
        lv_obj_set_size(line, 200, 2);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 28);
        lv_obj_set_style_bg_color(line, lv_color_hex(0x1abc9c), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_60, 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_radius(line, 1, 0);

        // Channel items
        for (int i = 0; i < STREAM_VISIBLE_ITEMS; i++) {
            stream_items_[i] = lv_label_create(stream_panel_);
            lv_obj_set_style_text_font(stream_items_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(stream_items_[i], lv_color_hex(0xecf0f1), 0);
            lv_obj_set_width(stream_items_[i], 220);
            lv_obj_set_style_pad_left(stream_items_[i], 10, 0);
            lv_obj_set_style_pad_ver(stream_items_[i], 6, 0);
            lv_label_set_long_mode(stream_items_[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(stream_items_[i], "");
            lv_obj_set_style_text_line_space(stream_items_[i], 4, 0);
            lv_obj_align(stream_items_[i], LV_ALIGN_TOP_LEFT, 5, 36 + i * 40);
        }

        // Hint
        lv_obj_t* hint = lv_label_create(stream_panel_);
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | BOOT = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);

        // Auto-hide timer
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->HideStreamSelection();
        };
        timer_args.arg = this;
        timer_args.name = "stream_sel_timeout";
        esp_timer_create(&timer_args, &stream_selection_timer_);

        lvgl_port_unlock();
    }

    void ShowStreamSelection() {
        // Check WiFi first
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (!netif) {
            GetDisplay()->ShowNotification("WiFi chua ket noi!");
            return;
        }
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK || ip_info.ip.addr == 0) {
            GetDisplay()->ShowNotification("WiFi chua ket noi!");
            return;
        }

        GetDisplay()->ShowNotification("Dang ket noi server...");

        // Read NVS here (caller stack is in internal SRAM — safe for flash ops)
        std::string server_url = "http://192.168.0.216:8001";
        {
            nvs_handle_t handle;
            if (nvs_open("stream", NVS_READONLY, &handle) == ESP_OK) {
                size_t len = 0;
                if (nvs_get_str(handle, "server_url", nullptr, &len) == ESP_OK && len > 0) {
                    char* buf = (char*)malloc(len);
                    if (buf && nvs_get_str(handle, "server_url", buf, &len) == ESP_OK) {
                        server_url = buf;
                    }
                    free(buf);
                }
                nvs_close(handle);
            }
        }

        // Fetch channels in a task to avoid blocking UI
        struct FetchCtx { XINGZHI_CUBE_1_54TFT_WIFI* self; std::string server_url; };
        auto* ctx = new FetchCtx{this, server_url};
        xTaskCreateWithCaps([](void* arg) {
            auto* c = static_cast<FetchCtx*>(arg);
            auto* self = c->self;
            std::string url = std::move(c->server_url);
            delete c;

            // Init StreamMiniTv if needed (for FetchChannels)
            if (!self->stream_minitv_) {
                self->stream_minitv_ = new StreamMiniTv(self->panel_, self->GetAudioCodec(), 240, 240);
                self->stream_minitv_->OnDisplayAcquire([]() {
                    lvgl_port_stop();
                });
                self->stream_minitv_->OnDisplayRelease([]() {
                    lvgl_port_resume();
                    lvgl_port_lock(0);
                    lv_obj_invalidate(lv_screen_active());
                    lvgl_port_unlock();
                });
                self->stream_minitv_->OnPlaybackFinished([self]() {
                    ESP_LOGI(TAG, "Stream playback finished");
                    self->StopStreamMode();
                });
                self->stream_minitv_->OnError([self](const std::string& err) {
                    ESP_LOGE(TAG, "Stream error: %s", err.c_str());
                    self->StopStreamMode();
                });
            }

            self->stream_minitv_->SetServerUrl(url);

            int channels = self->stream_minitv_->FetchChannels();
            if (channels <= 0) {
                self->GetDisplay()->ShowNotification("Khong tim thay kenh!");
                vTaskDeleteWithCaps(nullptr);
                return;
            }

            // Store channel names for UI
            self->stream_channel_names_.clear();
            for (int i = 0; i < channels; i++) {
                self->stream_channel_names_.push_back(self->stream_minitv_->GetChannelName(i));
            }

            // If only 1 channel, play directly
            if (channels == 1) {
                self->PlayStreamChannel(0);
                vTaskDeleteWithCaps(nullptr);
                return;
            }

            // Multiple channels → show selection UI
            if (!self->stream_panel_) {
                self->CreateStreamSelectionPanel();
            }

            self->stream_selection_mode_ = true;
            self->stream_selected_index_ = 0;
            self->UpdateStreamSelection();

            lvgl_port_lock(0);
            lv_obj_remove_flag(self->stream_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();

            esp_timer_stop(self->stream_selection_timer_);
            esp_timer_start_once(self->stream_selection_timer_, 15000000);

            vTaskDeleteWithCaps(nullptr);
        }, "fetch_stream", 6144, ctx, 5, nullptr, MALLOC_CAP_SPIRAM);
    }

    void UpdateStreamSelection() {
        if (!stream_panel_) return;

        int count = (int)stream_channel_names_.size();
        if (count == 0) return;

        int start = stream_selected_index_ - STREAM_VISIBLE_ITEMS / 2;
        if (start < 0) start = 0;
        if (start + STREAM_VISIBLE_ITEMS > count) {
            start = count - STREAM_VISIBLE_ITEMS;
            if (start < 0) start = 0;
        }

        lvgl_port_lock(0);

        char title[64];
        snprintf(title, sizeof(title), LV_SYMBOL_DOWNLOAD " Stream (%d/%d)",
                 stream_selected_index_ + 1, count);
        lv_label_set_text(stream_title_label_, title);

        for (int i = 0; i < STREAM_VISIBLE_ITEMS; i++) {
            int idx = start + i;
            if (idx >= count) {
                lv_label_set_text(stream_items_[i], "");
                lv_obj_set_style_bg_opa(stream_items_[i], LV_OPA_0, 0);
                continue;
            }

            char item_text[128];
            snprintf(item_text, sizeof(item_text), "%d. %s", idx + 1, stream_channel_names_[idx].c_str());
            lv_label_set_text(stream_items_[i], item_text);

            if (idx == stream_selected_index_) {
                lv_obj_set_style_bg_color(stream_items_[i], lv_color_hex(0x1abc9c), 0);
                lv_obj_set_style_bg_opa(stream_items_[i], LV_OPA_40, 0);
                lv_obj_set_style_text_color(stream_items_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_radius(stream_items_[i], 5, 0);
            } else {
                lv_obj_set_style_bg_opa(stream_items_[i], LV_OPA_0, 0);
                lv_obj_set_style_text_color(stream_items_[i], lv_color_hex(0xbdc3c7), 0);
            }
        }

        lvgl_port_unlock();

        esp_timer_stop(stream_selection_timer_);
        esp_timer_start_once(stream_selection_timer_, 15000000);
    }

    void HideStreamSelection() {
        stream_selection_mode_ = false;
        if (stream_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(stream_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
        }
        if (stream_selection_timer_) esp_timer_stop(stream_selection_timer_);
    }

    void StreamSelectionMoveUp() {
        if (!stream_selection_mode_) return;
        stream_selected_index_--;
        if (stream_selected_index_ < 0) stream_selected_index_ = (int)stream_channel_names_.size() - 1;
        UpdateStreamSelection();
    }

    void StreamSelectionMoveDown() {
        if (!stream_selection_mode_) return;
        stream_selected_index_++;
        if (stream_selected_index_ >= (int)stream_channel_names_.size()) stream_selected_index_ = 0;
        UpdateStreamSelection();
    }

    void StreamSelectionConfirm() {
        if (!stream_selection_mode_) return;
        int idx = stream_selected_index_;
        HideStreamSelection();
        PlayStreamChannel(idx);
    }

    void PlayStreamChannel(int channel_index) {
        if (stream_mode_) return;

        stream_mode_ = true;
        auto& app = Application::GetInstance();
        app.GetAudioService().EnableWakeWordDetection(false);
        app.GetAudioService().SuspendPowerManagement();
        power_save_timer_->SetEnabled(false);
        esp_wifi_set_ps(WIFI_PS_NONE);

        // Disconnect WebSocket/MQTT — free sockets + bandwidth for HTTP streaming
        app.ResetProtocol();
        ESP_LOGI(TAG, "Stream: protocol disconnected to free network resources");
        // Wait for protocol teardown to release internal DMA-capable memory
        vTaskDelay(pdMS_TO_TICKS(300));

        ESP_LOGI(TAG, "Stream: playing channel %d", channel_index);
        stream_minitv_->Play(channel_index);
    }

    void CreateMusicDisplay() {
        if (music_panel_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // ===== Full-screen overlay with gradient background =====
        music_panel_ = lv_obj_create(screen);
        lv_obj_set_size(music_panel_, 240, 240);
        lv_obj_align(music_panel_, LV_ALIGN_CENTER, 0, 0);
        // Dark gradient background: deep navy to dark purple
        lv_obj_set_style_bg_color(music_panel_, lv_color_hex(0x0a0a1a), 0);
        lv_obj_set_style_bg_grad_color(music_panel_, lv_color_hex(0x1a0a2e), 0);
        lv_obj_set_style_bg_grad_dir(music_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(music_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(music_panel_, 0, 0);
        lv_obj_set_style_radius(music_panel_, 0, 0);
        lv_obj_set_style_pad_all(music_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(music_panel_, LV_SCROLLBAR_MODE_OFF);
        
        // ===== Decorative top accent line (neon pink, compact) =====
        lv_obj_t* accent_line = lv_obj_create(music_panel_);
        lv_obj_set_size(accent_line, 160, 2);
        lv_obj_align(accent_line, LV_ALIGN_TOP_MID, 0, 3);
        lv_obj_set_style_bg_color(accent_line, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_bg_opa(accent_line, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(accent_line, 0, 0);
        lv_obj_set_style_radius(accent_line, 1, 0);
        lv_obj_set_style_shadow_color(accent_line, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_shadow_width(accent_line, 10, 0);
        lv_obj_set_style_shadow_spread(accent_line, 2, 0);
        lv_obj_set_style_shadow_opa(accent_line, LV_OPA_50, 0);
        
        // ===== Compact music icon (small circle) + state label inline =====
        music_icon_bg_ = lv_obj_create(music_panel_);
        lv_obj_set_size(music_icon_bg_, 30, 30);
        lv_obj_align(music_icon_bg_, LV_ALIGN_TOP_MID, -55, 6);
        lv_obj_set_style_bg_color(music_icon_bg_, lv_color_hex(0x1e0a3c), 0);
        lv_obj_set_style_bg_opa(music_icon_bg_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(music_icon_bg_, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_border_width(music_icon_bg_, 1, 0);
        lv_obj_set_style_border_opa(music_icon_bg_, LV_OPA_70, 0);
        lv_obj_set_style_radius(music_icon_bg_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_shadow_color(music_icon_bg_, lv_color_hex(0xff1493), 0);
        lv_obj_set_style_shadow_width(music_icon_bg_, 8, 0);
        lv_obj_set_style_shadow_spread(music_icon_bg_, 2, 0);
        lv_obj_set_style_shadow_opa(music_icon_bg_, LV_OPA_30, 0);
        lv_obj_set_style_pad_all(music_icon_bg_, 0, 0);
        
        music_icon_label_ = lv_label_create(music_icon_bg_);
        lv_label_set_text(music_icon_label_, LV_SYMBOL_AUDIO);
        lv_obj_set_style_text_color(music_icon_label_, lv_color_hex(0xff69b4), 0);
        lv_obj_set_style_text_font(music_icon_label_, &lv_font_montserrat_14, 0);
        lv_obj_center(music_icon_label_);
        
        // ===== State label (inline next to icon) =====
        music_state_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_state_label_, "");
        lv_obj_align(music_state_label_, LV_ALIGN_TOP_MID, 15, 10);
        lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x00ff88), 0);
        lv_obj_set_style_text_font(music_state_label_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_letter_space(music_state_label_, 1, 0);
        
        // ===== Track Title =====
        music_title_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_title_label_, "");
        lv_obj_set_width(music_title_label_, 220);
        lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 42);
        lv_label_set_long_mode(music_title_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(music_title_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(music_title_label_, GetTextFont(), 0);
        lv_obj_set_style_text_color(music_title_label_, lv_color_hex(0xffffff), 0);
        
        // ===== Artist / folder label (muted blue-white) =====
        music_artist_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_artist_label_, "");
        lv_obj_set_width(music_artist_label_, 220);
        lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 66);
        lv_label_set_long_mode(music_artist_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(music_artist_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(music_artist_label_, lv_color_hex(0x8899bb), 0);
        lv_obj_set_style_text_font(music_artist_label_, GetTextFont(), 0);
        
        // ===== Progress bar (slim, neon glow) =====

        music_progress_bar_ = lv_bar_create(music_panel_);
        lv_obj_set_size(music_progress_bar_, 200, 4);
        lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 90);
        lv_bar_set_range(music_progress_bar_, 0, 100);
        lv_bar_set_value(music_progress_bar_, 0, LV_ANIM_OFF);
        // Track background
        lv_obj_set_style_bg_color(music_progress_bar_, lv_color_hex(0x1a1a3e), 0);
        lv_obj_set_style_bg_opa(music_progress_bar_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(music_progress_bar_, 2, 0);
        // Indicator (neon pink with glow)
        lv_obj_set_style_bg_color(music_progress_bar_, lv_color_hex(0xff1493), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_color(music_progress_bar_, lv_color_hex(0xff69b4), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_dir(music_progress_bar_, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
        lv_obj_set_style_radius(music_progress_bar_, 2, LV_PART_INDICATOR);
        lv_obj_set_style_shadow_color(music_progress_bar_, lv_color_hex(0xff1493), LV_PART_INDICATOR);
        lv_obj_set_style_shadow_width(music_progress_bar_, 6, LV_PART_INDICATOR);
        lv_obj_set_style_shadow_spread(music_progress_bar_, 1, LV_PART_INDICATOR);
        lv_obj_set_style_shadow_opa(music_progress_bar_, LV_OPA_50, LV_PART_INDICATOR);
        
        // ===== Time label (below progress bar: "1:23 / 3:45") =====
        music_time_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_time_label_, "");
        lv_obj_align(music_time_label_, LV_ALIGN_TOP_MID, 0, 98);
        lv_obj_set_style_text_color(music_time_label_, lv_color_hex(0x8899bb), 0);
        lv_obj_set_style_text_font(music_time_label_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_align(music_time_label_, LV_TEXT_ALIGN_CENTER, 0);
        
        // ===== Current lyric line (bright white, 16px noto with Vietnamese, wrap) =====
        music_track_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_track_label_, "");
        lv_obj_set_size(music_track_label_, 236, 48);  // Full width, multi-line
        lv_obj_align(music_track_label_, LV_ALIGN_TOP_MID, 0, 116);
        lv_label_set_long_mode(music_track_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(music_track_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(music_track_label_, GetTextFont(), 0);
        
        // ===== Next lyric label (preview, lighter white, same 16px noto) =====
        music_next_lyric_label_ = lv_label_create(music_panel_);
        lv_label_set_text(music_next_lyric_label_, "");
        lv_obj_set_size(music_next_lyric_label_, 236, 40);  // Full width, multi-line
        lv_obj_align(music_next_lyric_label_, LV_ALIGN_TOP_MID, 0, 170);
        lv_label_set_long_mode(music_next_lyric_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(music_next_lyric_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(music_next_lyric_label_, lv_color_hex(0xaabbcc), 0);
        lv_obj_set_style_text_opa(music_next_lyric_label_, LV_OPA_70, 0);
        lv_obj_set_style_text_font(music_next_lyric_label_, GetTextFont(), 0);
        
        // ===== Spectrum bars (music visualizer, original size) =====
        // Colors cycling through neon spectrum
        const uint32_t bar_colors[] = {
            0xFF1493, 0xFF69B4, 0x00FF88, 0x00FFFF, 
            0x7B68EE, 0xFF6B6B, 0xFFD700, 0x00CED1,
            0xFF1493, 0xFF69B4, 0x00FF88, 0x00FFFF
        };
        for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
            spectrum_bars_[i] = lv_obj_create(music_panel_);
            lv_obj_set_size(spectrum_bars_[i], 10, 20);  // Original size
            lv_obj_align(spectrum_bars_[i], LV_ALIGN_BOTTOM_MID, 
                        (i - SPECTRUM_BAR_COUNT/2) * 16 + 8, -10);
            lv_obj_set_style_bg_color(spectrum_bars_[i], lv_color_hex(bar_colors[i]), 0);
            lv_obj_set_style_bg_opa(spectrum_bars_[i], LV_OPA_90, 0);
            lv_obj_set_style_border_width(spectrum_bars_[i], 0, 0);
            lv_obj_set_style_radius(spectrum_bars_[i], 3, 0);
            lv_obj_set_style_shadow_color(spectrum_bars_[i], lv_color_hex(bar_colors[i]), 0);
            lv_obj_set_style_shadow_width(spectrum_bars_[i], 8, 0);
            lv_obj_set_style_shadow_spread(spectrum_bars_[i], 2, 0);
            lv_obj_set_style_shadow_opa(spectrum_bars_[i], LV_OPA_60, 0);
            spectrum_heights_[i] = 20;
        }
        
        // ===== Multi-color Arc Rings (like smartwatch activity rings) =====
        // 3 concentric arcs with different colors, thicker, wider
        const uint32_t arc_ring_colors[SD_ARC_RING_COUNT] = {
            0x00ffcc, // Outermost: cyan-green
            0xaa66ff, // Purple
            0xffaa33  // Innermost: Orange-yellow
        };
        const int arc_ring_sizes[SD_ARC_RING_COUNT] = {140, 118, 96};
        const int arc_ring_widths[SD_ARC_RING_COUNT] = {8, 8, 8};
        
        for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
            sd_arc_rings_[i] = lv_arc_create(music_panel_);
            lv_obj_set_size(sd_arc_rings_[i], arc_ring_sizes[i], arc_ring_sizes[i]);
            lv_obj_align(sd_arc_rings_[i], LV_ALIGN_TOP_MID, 0, 4 + (140 - arc_ring_sizes[i]) / 2);
            lv_arc_set_bg_angles(sd_arc_rings_[i], 0, 360);
            lv_arc_set_rotation(sd_arc_rings_[i], 180);
            lv_arc_set_angles(sd_arc_rings_[i], 0, 80 + i * 40);
            lv_obj_remove_style(sd_arc_rings_[i], NULL, LV_PART_KNOB);
            lv_obj_clear_flag(sd_arc_rings_[i], LV_OBJ_FLAG_CLICKABLE);
            // Background arc (dim track)
            lv_obj_set_style_arc_width(sd_arc_rings_[i], arc_ring_widths[i], LV_PART_MAIN);
            lv_obj_set_style_arc_color(sd_arc_rings_[i], lv_color_hex(0x111128), LV_PART_MAIN);
            lv_obj_set_style_arc_opa(sd_arc_rings_[i], LV_OPA_70, LV_PART_MAIN);
            // Colored indicator
            lv_obj_set_style_arc_width(sd_arc_rings_[i], arc_ring_widths[i], LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(sd_arc_rings_[i], lv_color_hex(arc_ring_colors[i]), LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(sd_arc_rings_[i], LV_OPA_90, LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(sd_arc_rings_[i], true, LV_PART_INDICATOR);
            // Transparent bg
            lv_obj_set_style_bg_opa(sd_arc_rings_[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(sd_arc_rings_[i], 0, 0);
            lv_obj_set_style_pad_all(sd_arc_rings_[i], 0, 0);
            
            sd_arc_targets_[i] = 80 + i * 40;
            sd_arc_current_[i] = 80 + i * 40;
            
            lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
        }
        
        // Inner filled circle (album art area) - sits inside the arcs
        sd_album_inner_ = lv_obj_create(music_panel_);
        lv_obj_set_size(sd_album_inner_, 64, 64);
        lv_obj_align(sd_album_inner_, LV_ALIGN_TOP_MID, 0, 42);
        lv_obj_set_style_radius(sd_album_inner_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(sd_album_inner_, lv_color_hex(0x0a0e1e), 0);
        lv_obj_set_style_bg_opa(sd_album_inner_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(sd_album_inner_, lv_color_hex(0x222244), 0);
        lv_obj_set_style_border_width(sd_album_inner_, 1, 0);
        lv_obj_set_style_border_opa(sd_album_inner_, LV_OPA_60, 0);
        lv_obj_set_style_pad_all(sd_album_inner_, 0, 0);
        lv_obj_set_scrollbar_mode(sd_album_inner_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(sd_album_inner_, LV_OBJ_FLAG_SCROLLABLE);
        
        // Music icon inside the center circle
        sd_album_icon_ = lv_label_create(sd_album_inner_);
        lv_label_set_text(sd_album_icon_, LV_SYMBOL_AUDIO);
        lv_obj_center(sd_album_icon_);
        lv_obj_set_style_text_color(sd_album_icon_, lv_color_hex(0x88aaff), 0);
        lv_obj_set_style_text_font(sd_album_icon_, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_opa(sd_album_icon_, LV_OPA_70, 0);
        
        // Hide SD-specific widgets initially
        lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
        
        // SD time labels: left (elapsed) and right (track info)
        sd_time_left_ = lv_label_create(music_panel_);
        lv_label_set_text(sd_time_left_, "0:00");
        lv_obj_align(sd_time_left_, LV_ALIGN_TOP_LEFT, 20, 181);
        lv_obj_set_style_text_color(sd_time_left_, lv_color_hex(0x99aabb), 0);
        lv_obj_set_style_text_font(sd_time_left_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
        
        sd_time_right_ = lv_label_create(music_panel_);
        lv_label_set_text(sd_time_right_, "");
        lv_obj_align(sd_time_right_, LV_ALIGN_TOP_RIGHT, -20, 181);
        lv_obj_set_style_text_color(sd_time_right_, lv_color_hex(0x99aabb), 0);
        lv_obj_set_style_text_font(sd_time_right_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
        
        // SD control icons row
        sd_ctrl_row_ = lv_obj_create(music_panel_);
        lv_obj_set_size(sd_ctrl_row_, 200, 30);
        lv_obj_align(sd_ctrl_row_, LV_ALIGN_TOP_MID, 0, 198);
        lv_obj_set_style_bg_opa(sd_ctrl_row_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sd_ctrl_row_, 0, 0);
        lv_obj_set_style_pad_all(sd_ctrl_row_, 0, 0);
        lv_obj_set_scrollbar_mode(sd_ctrl_row_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(sd_ctrl_row_, LV_OBJ_FLAG_SCROLLABLE);
        
        sd_ctrl_prev_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_ctrl_prev_, LV_SYMBOL_PREV);
        lv_obj_align(sd_ctrl_prev_, LV_ALIGN_CENTER, -40, 0);
        lv_obj_set_style_text_color(sd_ctrl_prev_, lv_color_hex(0xccddee), 0);
        lv_obj_set_style_text_font(sd_ctrl_prev_, &lv_font_montserrat_14, 0);
        
        sd_ctrl_play_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_ctrl_play_, LV_SYMBOL_PAUSE);
        lv_obj_align(sd_ctrl_play_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_text_color(sd_ctrl_play_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(sd_ctrl_play_, &lv_font_montserrat_14, 0);
        
        sd_ctrl_next_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_ctrl_next_, LV_SYMBOL_NEXT);
        lv_obj_align(sd_ctrl_next_, LV_ALIGN_CENTER, 40, 0);
        lv_obj_set_style_text_color(sd_ctrl_next_, lv_color_hex(0xccddee), 0);
        lv_obj_set_style_text_font(sd_ctrl_next_, &lv_font_montserrat_14, 0);
        
        // Repeat mode icon (right of next button)
        sd_repeat_label_ = lv_label_create(sd_ctrl_row_);
        lv_label_set_text(sd_repeat_label_, "");
        lv_obj_align(sd_repeat_label_, LV_ALIGN_CENTER, 80, 0);
        lv_obj_set_style_text_color(sd_repeat_label_, lv_color_hex(0x66ddff), 0);
        lv_obj_set_style_text_font(sd_repeat_label_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
        
        lv_obj_add_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
        
        // Initially hidden
        lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        music_display_visible_ = false;
        
        lvgl_port_unlock();
    }

    void CreateVolumePopup() {
        if (volume_popup_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // ===== Volume popup container =====
        volume_popup_ = lv_obj_create(screen);
        lv_obj_set_size(volume_popup_, 180, 70);
        lv_obj_align(volume_popup_, LV_ALIGN_TOP_MID, 0, 40);
        // Semi-transparent dark background
        lv_obj_set_style_bg_color(volume_popup_, lv_color_hex(0x1a1a2e), 0);
        lv_obj_set_style_bg_opa(volume_popup_, LV_OPA_90, 0);
        lv_obj_set_style_border_color(volume_popup_, lv_color_hex(0x3498db), 0);
        lv_obj_set_style_border_width(volume_popup_, 2, 0);
        lv_obj_set_style_border_opa(volume_popup_, LV_OPA_70, 0);
        lv_obj_set_style_radius(volume_popup_, 12, 0);
        lv_obj_set_style_pad_all(volume_popup_, 8, 0);
        lv_obj_set_scrollbar_mode(volume_popup_, LV_SCROLLBAR_MODE_OFF);
        // Shadow for depth
        lv_obj_set_style_shadow_color(volume_popup_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_shadow_width(volume_popup_, 15, 0);
        lv_obj_set_style_shadow_spread(volume_popup_, 2, 0);
        lv_obj_set_style_shadow_opa(volume_popup_, LV_OPA_50, 0);
        
        // ===== Volume icon =====
        volume_icon_label_ = lv_label_create(volume_popup_);
        lv_label_set_text(volume_icon_label_, LV_SYMBOL_VOLUME_MAX);
        lv_obj_align(volume_icon_label_, LV_ALIGN_TOP_LEFT, 4, 4);
        lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0x3498db), 0);
        lv_obj_set_style_text_font(volume_icon_label_, &lv_font_montserrat_14, 0);
        
        // ===== Volume value label =====
        volume_value_label_ = lv_label_create(volume_popup_);
        lv_label_set_text(volume_value_label_, "70%");
        lv_obj_align(volume_value_label_, LV_ALIGN_TOP_RIGHT, -4, 4);
        lv_obj_set_style_text_color(volume_value_label_, lv_color_hex(0xecf0f1), 0);
        lv_obj_set_style_text_font(volume_value_label_, &lv_font_montserrat_14, 0);
        
        // ===== Volume progress bar =====
        volume_bar_ = lv_bar_create(volume_popup_);
        lv_obj_set_size(volume_bar_, 160, 14);
        lv_obj_align(volume_bar_, LV_ALIGN_BOTTOM_MID, 0, -4);
        lv_bar_set_range(volume_bar_, 0, 100);
        lv_bar_set_value(volume_bar_, 70, LV_ANIM_OFF);
        // Track background
        lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x2c3e50), 0);
        lv_obj_set_style_bg_opa(volume_bar_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(volume_bar_, 7, 0);
        // Indicator
        lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x3498db), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0x2ecc71), LV_PART_INDICATOR);
        lv_obj_set_style_bg_grad_dir(volume_bar_, LV_GRAD_DIR_HOR, LV_PART_INDICATOR);
        lv_obj_set_style_radius(volume_bar_, 7, LV_PART_INDICATOR);
        
        // Initially hidden
        lv_obj_add_flag(volume_popup_, LV_OBJ_FLAG_HIDDEN);
        
        // Create timer for auto-hide
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            if (self->volume_popup_) {
                lvgl_port_lock(0);
                lv_obj_add_flag(self->volume_popup_, LV_OBJ_FLAG_HIDDEN);
                lvgl_port_unlock();
            }
        };
        timer_args.arg = this;
        timer_args.name = "vol_popup";
        esp_timer_create(&timer_args, &volume_popup_timer_);
        
        lvgl_port_unlock();
    }

    void ShowVolumePopup(int volume) {
        if (!volume_popup_) {
            CreateVolumePopup();
        }
        if (!volume_popup_) return;
        
        lvgl_port_lock(0);
        
        // Update icon based on volume level
        if (volume == 0) {
            lv_label_set_text(volume_icon_label_, LV_SYMBOL_MUTE);
            lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0xe74c3c), 0);
        } else if (volume < 30) {
            lv_label_set_text(volume_icon_label_, LV_SYMBOL_VOLUME_MID);
            lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0xf39c12), 0);
        } else {
            lv_label_set_text(volume_icon_label_, LV_SYMBOL_VOLUME_MAX);
            lv_obj_set_style_text_color(volume_icon_label_, lv_color_hex(0x3498db), 0);
        }
        
        // Update value label
        char vol_str[8];
        snprintf(vol_str, sizeof(vol_str), "%d%%", volume);
        lv_label_set_text(volume_value_label_, vol_str);
        
        // Update progress bar with animation
        lv_bar_set_value(volume_bar_, volume, LV_ANIM_ON);
        
        // Update bar color based on volume
        if (volume == 0) {
            lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0xe74c3c), LV_PART_INDICATOR);
            lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0xc0392b), LV_PART_INDICATOR);
        } else if (volume >= 80) {
            lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x2ecc71), LV_PART_INDICATOR);
            lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0x27ae60), LV_PART_INDICATOR);
        } else {
            lv_obj_set_style_bg_color(volume_bar_, lv_color_hex(0x3498db), LV_PART_INDICATOR);
            lv_obj_set_style_bg_grad_color(volume_bar_, lv_color_hex(0x2ecc71), LV_PART_INDICATOR);
        }
        
        // Show popup
        lv_obj_remove_flag(volume_popup_, LV_OBJ_FLAG_HIDDEN);
        
        lvgl_port_unlock();
        
        // Reset and start auto-hide timer (2 seconds)
        esp_timer_stop(volume_popup_timer_);
        esp_timer_start_once(volume_popup_timer_, 2000000);  // 2 seconds
    }

    void ShowMusicDisplay(bool show) {
        if (!music_panel_) return;
        if (show == music_display_visible_) return;
        
        lvgl_port_lock(0);
        if (show) {
            lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
        music_display_visible_ = show;
    }

    void UpdateMusicDisplay() {
        if (!music_panel_) return;
        
        bool any_playing = false;
        
        // Keep display visible during music_mode_ even in brief STOPPED transitions
        if (music_mode_) {
            any_playing = true;
        }

        // Prevent power save sleep while media is actively playing
        if (music_mode_ || radio_mode_) {
            power_save_timer_->WakeUp();
        }
        
        // Check SD player
        if (mp3_player_ && mp3_player_->GetState() != Mp3PlayerState::STOPPED) {
            any_playing = true;
            lvgl_port_lock(0);
            
            // Title
            std::string track = mp3_player_->GetCurrentTrack();
            size_t pos = track.find_last_of("/");
            std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
            // Remove .mp3 extension
            size_t ext = name.find_last_of(".");
            if (ext != std::string::npos) name = name.substr(0, ext);
            const lv_font_t* sd_title_font = &font_vietnamese_16;  // always Vietnamese for SD filenames
            lv_obj_set_style_text_font(music_title_label_, sd_title_font, 0);
            lv_label_set_text(music_title_label_, StripUnsupportedGlyphs(name, sd_title_font).c_str());
            
            // ===== SD mode: reference-style layout =====
            // Hide shared widgets not used in SD layout
            lv_obj_add_flag(music_icon_bg_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(music_state_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_next_lyric_label_) lv_obj_add_flag(music_next_lyric_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(music_time_label_, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) lv_obj_add_flag(spectrum_bars_[i], LV_OBJ_FLAG_HIDDEN);
            }
            
            // Show SD-specific widgets
            for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                if (sd_arc_rings_[i]) lv_obj_clear_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
            }
            if (sd_album_inner_) lv_obj_clear_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_left_) lv_obj_clear_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_right_) lv_obj_clear_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
            if (sd_ctrl_row_) lv_obj_clear_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
            
            // Song title - centered below album circle
            lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 136);
            lv_obj_set_width(music_title_label_, 210);
            
            // Artist/folder below title
            size_t folder_end = track.find_last_of("/");
            std::string folder = "";
            if (folder_end != std::string::npos && folder_end > 0) {
                size_t folder_start = track.find_last_of("/", folder_end - 1);
                if (folder_start != std::string::npos) {
                    folder = track.substr(folder_start + 1, folder_end - folder_start - 1);
                }
            }
            // Hide folder label if it's just the SD card mount name or empty
            if (folder == "sdcard" || folder.empty()) {
                lv_obj_add_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            } else {
                const lv_font_t* sd_artist_font = &font_vietnamese_16;  // always Vietnamese for SD folder names
                lv_obj_set_style_text_font(music_artist_label_, sd_artist_font, 0);
                lv_label_set_text(music_artist_label_, StripUnsupportedGlyphs(folder, sd_artist_font).c_str());
                lv_obj_clear_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 156);
                lv_obj_set_width(music_artist_label_, 210);
            }
            
            // ===== Multi-color arc rings - bounce to music =====
            if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                // Spin the music icon at center
                sd_icon_rotation_ = (sd_icon_rotation_ + 15) % 3600;  // ~0.5°/frame
                if (sd_album_icon_) {
                    lv_obj_set_style_transform_pivot_x(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_pivot_y(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_rotation(sd_album_icon_, sd_icon_rotation_, 0);
                }
                
                // Rotate all arc rings smoothly in the same direction
                sd_arc_base_rotation_ = (sd_arc_base_rotation_ + 3) % 360;
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    if (sd_arc_rings_[i]) {
                        lv_arc_set_rotation(sd_arc_rings_[i], sd_arc_base_rotation_);
                    }
                }
                
                // Generate new random targets faster (every ~10 frames ≈ beat tempo)
                sd_ring_angle_ = (sd_ring_angle_ + 1) % 10;
                if (sd_ring_angle_ == 0) {
                    for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                        spectrum_seed_ = spectrum_seed_ * 1103515245 + 12345;
                        sd_arc_targets_[i] = 50 + (int)((spectrum_seed_ >> 8) % 300);
                    }
                }
                // Faster interpolation toward targets (divide by 3 instead of 4)
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    int diff = sd_arc_targets_[i] - sd_arc_current_[i];
                    sd_arc_current_[i] += diff / 3 + (diff > 0 ? 2 : (diff < 0 ? -2 : 0));
                    if (sd_arc_rings_[i]) {
                        lv_arc_set_angles(sd_arc_rings_[i], 0, sd_arc_current_[i]);
                    }
                }
            } else {
                // Paused: keep icon at last rotation
                if (sd_album_icon_) {
                    lv_obj_set_style_transform_pivot_x(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_pivot_y(sd_album_icon_, lv_pct(50), 0);
                    lv_obj_set_style_transform_rotation(sd_album_icon_, sd_icon_rotation_, 0);
                }
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    if (sd_arc_current_[i] > 40 + i * 20) {
                        sd_arc_current_[i] -= 4;
                    }
                    if (sd_arc_rings_[i]) {
                        lv_arc_set_angles(sd_arc_rings_[i], 0, sd_arc_current_[i]);
                    }
                }
            }
            
            // ===== Progress bar - positioned below artist =====
            lv_obj_set_size(music_progress_bar_, 190, 3);
            lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 174);
            // Cycling progress (no total duration for MP3)
            int64_t sd_elapsed_ms = mp3_player_->GetPlayTimeMs();
            int sd_progress = (int)((sd_elapsed_ms / 1000) % 240) * 100 / 240;
            lv_bar_set_value(music_progress_bar_, sd_progress, LV_ANIM_ON);
            
            // Time labels beside progress bar
            if (sd_time_left_) {
                lv_label_set_text(sd_time_left_, FormatTimeMs(sd_elapsed_ms).c_str());
            }
            if (sd_time_right_) {
                char track_info[32];
                snprintf(track_info, sizeof(track_info), "%d/%d",
                         mp3_player_->GetCurrentIndex() + 1, mp3_player_->GetPlaylistSize());
                lv_label_set_text(sd_time_right_, track_info);
            }
            
            // Track label hidden in SD mode (use ctrl row instead)
            lv_label_set_text(music_track_label_, "");
            
            // Control icons: update play/pause state
            if (sd_ctrl_play_) {
                if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                    lv_label_set_text(sd_ctrl_play_, LV_SYMBOL_PAUSE);
                } else {
                    lv_label_set_text(sd_ctrl_play_, LV_SYMBOL_PLAY);
                }
            }
            
            // Repeat mode icon
            if (sd_repeat_label_) {
                auto rmode = mp3_player_->GetRepeatMode();
                if (rmode == Mp3RepeatMode::REPEAT_ONE) {
                    lv_label_set_text(sd_repeat_label_, LV_SYMBOL_LOOP " 1");
                    lv_obj_clear_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                } else if (rmode == Mp3RepeatMode::REPEAT_ALL) {
                    lv_label_set_text(sd_repeat_label_, LV_SYMBOL_LOOP);
                    lv_obj_clear_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                } else if (rmode == Mp3RepeatMode::SHUFFLE) {
                    lv_label_set_text(sd_repeat_label_, LV_SYMBOL_SHUFFLE);
                    lv_obj_clear_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(sd_repeat_label_, LV_OBJ_FLAG_HIDDEN);
                }
            }
            
            lvgl_port_unlock();
        }
        
        // Check stream player (skip when radio is active - radio uses StreamPlayer internally)
        int stream_state = StreamPlayer_GetState();
        if (stream_state >= 1 && stream_state <= 3 && !radio_mode_) {  // SEARCHING, BUFFERING, PLAYING
            any_playing = true;
            lvgl_port_lock(0);
            
            // Hide SD-specific widgets in stream mode
            for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                if (sd_arc_rings_[i]) lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
            }
            if (sd_album_inner_) lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_left_) lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_right_) lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
            if (sd_ctrl_row_) lv_obj_add_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
            // Restore shared widgets for stream mode
            lv_obj_clear_flag(music_icon_bg_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_state_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_next_lyric_label_) lv_obj_clear_flag(music_next_lyric_label_, LV_OBJ_FLAG_HIDDEN);
            if (music_time_label_) {
                lv_obj_clear_flag(music_time_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(music_time_label_, LV_ALIGN_TOP_MID, 0, 98);
            }
            // Restore shared widget positions
            lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 42);
            lv_obj_set_width(music_title_label_, 220);
            lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 66);
            lv_obj_set_width(music_artist_label_, 220);
            lv_obj_set_size(music_progress_bar_, 200, 4);
            lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 90);
            // Show spectrum bars
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) lv_obj_clear_flag(spectrum_bars_[i], LV_OBJ_FLAG_HIDDEN);
            }
            
            const char* title = StreamPlayer_GetTitle();
            
            if (title && strlen(title) > 0) {
                const lv_font_t* title_font = GetTextFont();
                lv_obj_set_style_text_font(music_title_label_, title_font, 0);
                lv_label_set_text(music_title_label_, StripUnsupportedGlyphs(title, title_font).c_str());
            } else {
                lv_label_set_text(music_title_label_, "Searching...");
            }
            
            const char* artist = StreamPlayer_GetArtist();
            if (artist && strlen(artist) > 0) {
                const lv_font_t* viet_font = GetTextFont();
                lv_obj_set_style_text_font(music_artist_label_, viet_font, 0);
                lv_label_set_text(music_artist_label_, StripUnsupportedGlyphs(artist, viet_font).c_str());
            } else {
                lv_label_set_text(music_artist_label_, "Online Stream");
            }
            
            // Show progress bar and reset spectrum width in streaming mode
            lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                if (spectrum_bars_[i]) {
                    lv_obj_set_width(spectrum_bars_[i], 10);
                }
            }
            
            // State
            if (stream_state == 1) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_REFRESH " Searching...");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x3498db), 0);
            } else if (stream_state == 2) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_DOWNLOAD " Buffering...");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0xf39c12), 0);
            } else if (stream_state == 3) {
                lv_label_set_text(music_state_label_, LV_SYMBOL_PLAY " Streaming");
                lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x2ecc71), 0);
            }
            
            // Lyric display: main = CURRENT (accurate timing, bright white)
            // Secondary = NEXT (preview, dimmer)
            const lv_font_t* lyrics_font = GetTextFont();
            const char* current_lyric = StreamPlayer_GetCurrentLyricText();
            if (current_lyric && strlen(current_lyric) > 0) {
                lv_obj_set_style_text_font(music_track_label_, lyrics_font, 0);
                lv_label_set_text(music_track_label_, StripUnsupportedGlyphs(current_lyric, lyrics_font).c_str());
                // Center align for lyrics
                lv_obj_align(music_track_label_, LV_ALIGN_TOP_MID, 0, 116);
                lv_obj_set_style_text_align(music_track_label_, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0xffffff), 0);
                lv_obj_set_style_text_opa(music_track_label_, LV_OPA_COVER, 0);
            } else {
                int lyric_count = StreamPlayer_GetLyricCount();
                if (lyric_count > 0) {
                    lv_label_set_text(music_track_label_, LV_SYMBOL_AUDIO " ...");
                } else {
                    lv_label_set_text(music_track_label_, "");
                }
                lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0x6677aa), 0);
            }
            
            // Secondary line: NEXT lyric (preview, dimmer)
            if (music_next_lyric_label_) {
                const char* next_lyric = StreamPlayer_GetNextLyricText();
                if (next_lyric && strlen(next_lyric) > 0) {
                    lv_obj_set_style_text_font(music_next_lyric_label_, lyrics_font, 0);
                    lv_label_set_text(music_next_lyric_label_, StripUnsupportedGlyphs(next_lyric, lyrics_font).c_str());
                } else {
                    lv_label_set_text(music_next_lyric_label_, "");
                }
            }
            
            // Progress based on play time with estimated duration
            int64_t play_ms = StreamPlayer_GetPlayTimeMs();
            int64_t duration_ms = StreamPlayer_GetEstimatedDurationMs();
            int progress = (duration_ms > 0) ? (int)(play_ms * 100 / duration_ms) : 0;
            if (progress > 100) progress = 100;
            lv_bar_set_value(music_progress_bar_, progress, LV_ANIM_ON);
            
            // Time label: "1:23 / 3:45"
            if (music_time_label_) {
                std::string time_str = FormatTimeMs(play_ms) + " / " + FormatTimeMs(duration_ms);
                lv_label_set_text(music_time_label_, time_str.c_str());
            }
            
            // Animate spectrum bars
            UpdateSpectrumBars(stream_state == 3);  // PLAYING state
            
            lvgl_port_unlock();
        }
        
        // Check radio player
        int radio_state = RadioPlayer_GetState();
        if (radio_state >= 1 && radio_state <= 3) {  // CONNECTING, BUFFERING, PLAYING
            any_playing = true;
            lvgl_port_lock(0);
            
            // One-time layout setup: only on first frame or when re-entering radio mode
            if (!radio_ui_layout_done_) {
                // Hide SD-specific widgets
                for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                    if (sd_arc_rings_[i]) lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
                }
                if (sd_album_inner_) lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
                if (sd_time_left_) lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
                if (sd_time_right_) lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
                if (sd_ctrl_row_) lv_obj_add_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
                // Restore shared widgets
                lv_obj_clear_flag(music_icon_bg_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(music_state_label_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);
                if (music_next_lyric_label_) lv_obj_clear_flag(music_next_lyric_label_, LV_OBJ_FLAG_HIDDEN);
                if (music_time_label_) {
                    lv_obj_clear_flag(music_time_label_, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_align(music_time_label_, LV_ALIGN_TOP_MID, 0, 118);
                }
                // Radio layout positions
                lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 44);
                lv_obj_set_width(music_title_label_, 220);
                lv_obj_align(music_artist_label_, LV_ALIGN_TOP_MID, 0, 72);
                lv_obj_set_width(music_artist_label_, 220);
                lv_obj_set_size(music_progress_bar_, 200, 4);
                lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 100);
                lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
                for (int i = 0; i < SPECTRUM_BAR_COUNT; i++) {
                    if (spectrum_bars_[i]) {
                        lv_obj_clear_flag(spectrum_bars_[i], LV_OBJ_FLAG_HIDDEN);
                        lv_obj_set_width(spectrum_bars_[i], 10);
                    }
                }
                // Set fonts once
                const lv_font_t* radio_font = &font_vietnamese_16;
                lv_obj_set_style_text_font(music_title_label_, radio_font, 0);
                lv_obj_set_style_text_font(music_artist_label_, radio_font, 0);
                lv_obj_set_style_text_font(music_state_label_, radio_font, 0);
                lv_obj_set_style_text_font(music_track_label_, radio_font, 0);
                lv_obj_align(music_track_label_, LV_ALIGN_TOP_RIGHT, -2, 140);
                lv_obj_set_style_text_align(music_track_label_, LV_TEXT_ALIGN_RIGHT, 0);
                lv_obj_set_style_text_color(music_track_label_, lv_color_hex(0x6677aa), 0);
                // Static hint at bottom
                if (music_next_lyric_label_) {
                    lv_label_set_text(music_next_lyric_label_, "2x Boot = Tho\xc3\xa1t");
                    lv_obj_set_style_text_font(music_next_lyric_label_, radio_font, 0);
                    lv_obj_set_style_text_color(music_next_lyric_label_, lv_color_hex(0x445566), 0);
                    lv_obj_align(music_next_lyric_label_, LV_ALIGN_BOTTOM_MID, 0, -30);
                }
                radio_ui_layout_done_ = true;
            }
            
            // Update station name/description only when station changes
            int station_idx = RadioPlayer_GetCurrentStation();
            if (station_idx != radio_last_station_) {
                radio_last_station_ = station_idx;
                const char* station_name = RadioPlayer_GetStationName(station_idx);
                if (station_name && strlen(station_name) > 0) {
                    char display_name[160];
                    snprintf(display_name, sizeof(display_name), "~ %s ~", station_name);
                    lv_label_set_text(music_title_label_, display_name);
                } else {
                    lv_label_set_text(music_title_label_, "Radio");
                }
                const char* station_desc = RadioPlayer_GetStationDesc(station_idx);
                if (station_desc && strlen(station_desc) > 0) {
                    lv_label_set_text(music_artist_label_, station_desc);
                } else {
                    lv_label_set_text(music_artist_label_, "Internet Radio");
                }
                char track_info[64];
                snprintf(track_info, sizeof(track_info), "\xc4\x90\xc3\xa0i %d / %d",
                         station_idx + 1, RadioPlayer_GetStationCount());
                lv_label_set_text(music_track_label_, track_info);
            }
            
            // Update state label only when state changes
            if (radio_state != radio_last_state_) {
                radio_last_state_ = radio_state;
                if (radio_state == 1) {
                    lv_label_set_text(music_state_label_, LV_SYMBOL_REFRESH " \xc4\x90" "ang k\xe1\xba\xbft n\xe1\xbb\x91i...");
                    lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x3498db), 0);
                } else if (radio_state == 2) {
                    lv_label_set_text(music_state_label_, LV_SYMBOL_DOWNLOAD " \xc4\x90" "ang t\xe1\xba\xa3i...");
                    lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0xf39c12), 0);
                } else if (radio_state == 3) {
                    lv_label_set_text(music_state_label_, LV_SYMBOL_AUDIO " \xc4\x90\xc3\xa0i ph\xc3\xa1t");
                    lv_obj_set_style_text_color(music_state_label_, lv_color_hex(0x00ff88), 0);
                }
            }
            
            // Dynamic content: elapsed time (always updates)
            if (music_time_label_) {
                int64_t radio_elapsed = (radio_start_time_ > 0) ? 
                    (esp_timer_get_time() - radio_start_time_) / 1000 : 0;
                std::string time_str = FormatTimeMs(radio_elapsed);
                lv_label_set_text(music_time_label_, time_str.c_str());
            }
            
            // Progress: smooth cycling animation for live radio
            static int radio_anim_progress = 0;
            if (radio_state == 3) {
                radio_anim_progress = (radio_anim_progress + 1) % 100;
            }
            lv_bar_set_value(music_progress_bar_, radio_anim_progress, LV_ANIM_OFF);
            
            // Animate spectrum bars
            UpdateSpectrumBars(radio_state == 3);
            
            lvgl_port_unlock();
        }
        
        ShowMusicDisplay(any_playing);
    }

    static void MusicDisplayTimerCallback(void* arg) {
        auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
        self->UpdateMusicDisplay();
    }

    void StartMusicDisplayTimer() {
        if (music_display_timer_) return;
        
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = MusicDisplayTimerCallback;
        timer_args.arg = this;
        timer_args.name = "music_disp";
        esp_timer_create(&timer_args, &music_display_timer_);
        esp_timer_start_periodic(music_display_timer_, 300000);  // 300ms interval (faster lyric sync)
    }

    // ========== DT78-style Clock Display ==========
    void CreateClockDisplay() {
        if (clock_panel_) return;

        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        // Full-screen black background
        clock_panel_ = lv_obj_create(screen);
        lv_obj_set_size(clock_panel_, 240, 240);
        lv_obj_align(clock_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(clock_panel_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(clock_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(clock_panel_, 0, 0);
        lv_obj_set_style_radius(clock_panel_, 0, 0);
        lv_obj_set_style_pad_all(clock_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(clock_panel_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);

        // === Colorful arc rings (3 segments, rainbow gradient) ===
        // Arc 1: top-right — pink to orange (start=300, end=60)
        // Arc 2: left — blue to purple (start=150, end=270)
        // Arc 3: bottom-right — cyan to green-yellow (start=60, end=150)
        static const uint32_t arc_colors[] = { 0xff1493, 0x00bfff, 0x00ff88 };
        static const int arc_start[] = { 300, 150, 60 };
        static const int arc_end[] = { 60, 270, 150 };
        for (int i = 0; i < CLOCK_ARC_COUNT; i++) {
            clock_arcs_[i] = lv_arc_create(clock_panel_);
            lv_obj_set_size(clock_arcs_[i], 230, 230);
            lv_obj_align(clock_arcs_[i], LV_ALIGN_CENTER, 0, 0);
            lv_arc_set_rotation(clock_arcs_[i], 0);
            lv_arc_set_bg_angles(clock_arcs_[i], 0, 360);
            lv_arc_set_range(clock_arcs_[i], 0, 360);
            lv_arc_set_value(clock_arcs_[i], 0);
            // Hide background track
            lv_obj_set_style_arc_width(clock_arcs_[i], 8, LV_PART_MAIN);
            lv_obj_set_style_arc_color(clock_arcs_[i], lv_color_hex(0x111118), LV_PART_MAIN);
            lv_obj_set_style_arc_opa(clock_arcs_[i], LV_OPA_COVER, LV_PART_MAIN);
            // Indicator (colored arc)
            lv_obj_set_style_arc_width(clock_arcs_[i], 8, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(clock_arcs_[i], lv_color_hex(arc_colors[i]), LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(clock_arcs_[i], LV_OPA_COVER, LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(clock_arcs_[i], true, LV_PART_INDICATOR);
            // Hide knob
            lv_obj_set_style_pad_all(clock_arcs_[i], 0, LV_PART_KNOB);
            lv_obj_set_style_bg_opa(clock_arcs_[i], LV_OPA_TRANSP, LV_PART_KNOB);
            // Set arc segment angles via rotation + value
            lv_arc_set_bg_angles(clock_arcs_[i], arc_start[i], arc_end[i] >= arc_start[i] ? arc_end[i] : arc_end[i] + 360);
            lv_arc_set_range(clock_arcs_[i], 0, 100);
            lv_arc_set_value(clock_arcs_[i], 100);
            // Remove clickable
            lv_obj_remove_flag(clock_arcs_[i], LV_OBJ_FLAG_CLICKABLE);
        }

        // Date label (top center: "YY-MM-DD")
        clock_date_label_ = lv_label_create(clock_panel_);
        lv_obj_set_width(clock_date_label_, LV_SIZE_CONTENT);
        lv_obj_set_height(clock_date_label_, LV_SIZE_CONTENT);
        lv_obj_align(clock_date_label_, LV_ALIGN_CENTER, 0, -68);
        lv_label_set_text(clock_date_label_, "26-04-03");
        lv_obj_set_style_text_font(clock_date_label_, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(clock_date_label_, lv_color_hex(0x999999), 0);

        // Hour label (large, centered, above middle)
        clock_hour_label_ = lv_label_create(clock_panel_);
        lv_obj_set_width(clock_hour_label_, LV_SIZE_CONTENT);
        lv_obj_set_height(clock_hour_label_, LV_SIZE_CONTENT);
        lv_obj_align(clock_hour_label_, LV_ALIGN_CENTER, 0, -22);
        lv_label_set_text(clock_hour_label_, "10");
        lv_obj_set_style_text_font(clock_hour_label_, &lv_font_montserrat_48, 0);
        lv_obj_set_style_text_color(clock_hour_label_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_align(clock_hour_label_, LV_TEXT_ALIGN_CENTER, 0);

        // Minute label (large, centered, below middle)
        clock_minute_label_ = lv_label_create(clock_panel_);
        lv_obj_set_width(clock_minute_label_, LV_SIZE_CONTENT);
        lv_obj_set_height(clock_minute_label_, LV_SIZE_CONTENT);
        lv_obj_align(clock_minute_label_, LV_ALIGN_CENTER, 0, 30);
        lv_label_set_text(clock_minute_label_, "45");
        lv_obj_set_style_text_font(clock_minute_label_, &lv_font_montserrat_48, 0);
        lv_obj_set_style_text_color(clock_minute_label_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_align(clock_minute_label_, LV_TEXT_ALIGN_CENTER, 0);

        // Day label (abbreviated, below minute)
        clock_day_label_ = lv_label_create(clock_panel_);
        lv_obj_set_width(clock_day_label_, LV_SIZE_CONTENT);
        lv_obj_set_height(clock_day_label_, LV_SIZE_CONTENT);
        lv_obj_align(clock_day_label_, LV_ALIGN_CENTER, 0, 72);
        lv_label_set_text(clock_day_label_, "SUN");
        lv_obj_set_style_text_font(clock_day_label_, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(clock_day_label_, lv_color_hex(0x888888), 0);

        // Battery label (bottom)
        clock_batt_label_ = lv_label_create(clock_panel_);
        lv_obj_set_width(clock_batt_label_, LV_SIZE_CONTENT);
        lv_obj_set_height(clock_batt_label_, LV_SIZE_CONTENT);
        lv_obj_align(clock_batt_label_, LV_ALIGN_CENTER, 0, 95);
        lv_label_set_text(clock_batt_label_, LV_SYMBOL_BATTERY_FULL);
        lv_obj_set_style_text_font(clock_batt_label_, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(clock_batt_label_, lv_color_hex(0x00bfff), 0);

        lvgl_port_unlock();
    }

    void ShowClockDisplay(bool show) {
        if (!clock_panel_) return;
        if (show == clock_display_visible_) return;

        lvgl_port_lock(0);
        if (show) {
            lv_obj_remove_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
            UpdateClockDisplayLocked();
        } else {
            lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
        clock_display_visible_ = show;
    }

    void UpdateClockDisplayLocked() {
        // Must be called with lvgl_port_lock held
        time_t now = time(NULL);
        struct tm* tm = localtime(&now);
        if (!tm) return;

        char buf[32];

        // Date: YY-MM-DD
        snprintf(buf, sizeof(buf), "%02d-%02d-%02d", (tm->tm_year + 1900) % 100, tm->tm_mon + 1, tm->tm_mday);
        lv_label_set_text(clock_date_label_, buf);

        // Hour (24h format)
        snprintf(buf, sizeof(buf), "%02d", tm->tm_hour);
        lv_label_set_text(clock_hour_label_, buf);

        // Minute
        snprintf(buf, sizeof(buf), "%02d", tm->tm_min);
        lv_label_set_text(clock_minute_label_, buf);

        // Day of week (abbreviated)
        static const char* days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
        lv_label_set_text(clock_day_label_, days[tm->tm_wday]);

        // Battery
        int batt_level = power_manager_ ? power_manager_->GetBatteryLevel() : 0;
        const char* batt_icon = LV_SYMBOL_BATTERY_FULL;
        uint32_t batt_color = 0x00bfff;
        if (batt_level <= 10) { batt_icon = LV_SYMBOL_BATTERY_EMPTY; batt_color = 0xff4444; }
        else if (batt_level <= 30) { batt_icon = LV_SYMBOL_BATTERY_1; batt_color = 0xffaa44; }
        else if (batt_level <= 50) { batt_icon = LV_SYMBOL_BATTERY_2; batt_color = 0xdddd44; }
        else if (batt_level <= 75) { batt_icon = LV_SYMBOL_BATTERY_3; batt_color = 0x88dd66; }
        lv_label_set_text(clock_batt_label_, batt_icon);
        lv_obj_set_style_text_color(clock_batt_label_, lv_color_hex(batt_color), 0);

        // Animate arc rotation (slowly spin the arcs)
        clock_arc_rotation_ = (clock_arc_rotation_ + 6) % 360;
        for (int i = 0; i < CLOCK_ARC_COUNT; i++) {
            if (clock_arcs_[i]) {
                // Each arc rotates at different speed/direction
                int rot = clock_arc_rotation_ * (i % 2 == 0 ? 1 : -1) + i * 120;
                lv_arc_set_rotation(clock_arcs_[i], rot % 360);
            }
        }
    }

    void UpdateClockDisplay() {
        if (!clock_panel_) return;

        // Auto-hide clock when AI is listening or speaking
        if (clock_display_visible_) {
            auto state = Application::GetInstance().GetDeviceState();
            if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
                ShowClockDisplay(false);
                return;
            }
        }

        if (!clock_display_visible_) return;

        lvgl_port_lock(0);
        UpdateClockDisplayLocked();
        lvgl_port_unlock();
    }

    static void ClockDisplayTimerCallback(void* arg) {
        auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
        self->UpdateClockDisplay();
    }

    void StartClockDisplayTimer() {
        if (clock_display_timer_) return;

        esp_timer_create_args_t timer_args = {};
        timer_args.callback = ClockDisplayTimerCallback;
        timer_args.arg = this;
        timer_args.name = "clock_disp";
        esp_timer_create(&timer_args, &clock_display_timer_);
        esp_timer_start_periodic(clock_display_timer_, 500000);  // 500ms — balanced between animation and CPU
    }

    // ========== PC Info Display Mode ==========
    void StartPcInfoMode() {
        if (pc_info_mode_) return;

        // Read server URL from NVS (same as stream mode)
        std::string server_url = "http://192.168.0.216:8001";
        {
            nvs_handle_t handle;
            if (nvs_open("stream", NVS_READONLY, &handle) == ESP_OK) {
                size_t len = 0;
                if (nvs_get_str(handle, "server_url", nullptr, &len) == ESP_OK && len > 0) {
                    char* buf = (char*)malloc(len);
                    if (buf && nvs_get_str(handle, "server_url", buf, &len) == ESP_OK) {
                        server_url = buf;
                    }
                    free(buf);
                }
                nvs_close(handle);
            }
        }

        if (!pc_info_display_) {
            pc_info_display_ = new PcInfoDisplay(240, 240);
            pc_info_display_->Create();
        }
        pc_info_display_->SetServerUrl(server_url);
        pc_info_display_->Show(true);
        pc_info_display_->Start();
        pc_info_mode_ = true;
        ESP_LOGI(TAG, "PC Info mode started (server: %s)", server_url.c_str());
    }

    void StopPcInfoMode() {
        if (!pc_info_mode_) return;
        if (pc_info_display_) {
            pc_info_display_->Stop();
            pc_info_display_->Show(false);
        }
        pc_info_mode_ = false;
        ESP_LOGI(TAG, "PC Info mode stopped");
    }

    // ─── Helper to read PC info server URL from NVS ────────────────────────
    std::string GetPcInfoServerUrl() {
        std::string url = "http://192.168.0.216:8001";
        nvs_handle_t handle;
        if (nvs_open("stream", NVS_READONLY, &handle) == ESP_OK) {
            size_t len = 0;
            if (nvs_get_str(handle, "server_url", nullptr, &len) == ESP_OK && len > 0) {
                char* buf = (char*)malloc(len);
                if (buf && nvs_get_str(handle, "server_url", buf, &len) == ESP_OK) {
                    url = buf;
                }
                free(buf);
            }
            nvs_close(handle);
        }
        return url;
    }

    // ─── Register MCP tool so LLM can query PC stats ───────────────────────
    void RegisterPcInfoMcpTool() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool(
            "self.pc_info.get_stats",
            "L\xe1\xba\xa5y th\xc3\xb4ng tin PC th\xe1\xbb\xb1" "c th\xe1\xbb\x9di: CPU%, GPU%, RAM%, \xc4\x91\xc4\xa9" "a c\xe1\xba\xa9ng%, nhi\xe1\xbb\x87t \xc4\x91\xe1\xbb\x99 CPU/GPU, t\xe1\xba\xa7n s\xe1\xbb\x91 CPU, VRAM, dung l\xc6\xb0\xe1\xbb\xa3ng RAM, FPS stream.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                std::string url = GetPcInfoServerUrl();
                std::string json = PcInfoDisplay::FetchStatsJson(url);
                if (json.empty()) {
                    return std::string("Kh\xc3\xb4ng k\xe1\xba\xbft n\xe1\xbb\x91i \xc4\x91\xe1\xba\xbfn PC server: " + url);
                }
                return json;
            }
        );
        ESP_LOGI(TAG, "PC Info MCP tool registered");
    }

    // ─── Register Telegram MCP tools so LLM can send notifications ──────────
    void RegisterTelegramMcpTools() {
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool(
            "notify.telegram.send",
            "Gửi tin nhắn Telegram tới chủ nhân.",
            PropertyList({
                Property("message", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                std::string msg = properties["message"].value<std::string>();
                return TelegramSend(msg);
            }
        );

        mcp.AddTool(
            "notify.telegram.set_chat_id",
            "Lưu chat_id Telegram vào NVS.",
            PropertyList({
                Property("chat_id", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                std::string chat_id = properties["chat_id"].value<std::string>();
                TelegramSetChatId(chat_id);
                return std::string("Đã lưu chat_id: " + chat_id);
            }
        );

        mcp.AddTool(
            "phone.find",
            "Gửi thông báo Telegram để giúp chủ nhân tìm điện thoại bị mất.",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                auto* display = GetDisplay();
                if (display) {
                    display->ShowNotification("📱 Find your phone!");
                }
                // Send 5 times with 3s interval on a background task
                xTaskCreate([](void*) {
                    for (int i = 0; i < 5; i++) {
                        TelegramSend("📱 Find your phone! Điện thoại đang kêu — hãy tìm nó nhé!");
                        if (i < 4) vTaskDelay(pdMS_TO_TICKS(3000));
                    }
                    vTaskDelete(nullptr);
                }, "phone_find", 4096, nullptr, 5, nullptr);
                return std::string("ok");
            }
        );

        ESP_LOGI(TAG, "Telegram MCP tools registered");
    }

    void InitializePowerManager() {
        power_manager_ = new PowerManager(GPIO_NUM_38);
        power_manager_->OnChargingStatusChanged([this](bool is_charging) {
            if (is_charging) {
                power_save_timer_->SetEnabled(false);
            } else {
                power_save_timer_->SetEnabled(true);
            }
        });
    }

    void InitializePowerSaveTimer() {
        // GPIO 21 now used for LED strip - power control disabled
        // rtc_gpio_init(GPIO_NUM_21);
        // rtc_gpio_set_direction(GPIO_NUM_21, RTC_GPIO_MODE_OUTPUT_ONLY);
        // rtc_gpio_set_level(GPIO_NUM_21, 1);

        // Load saved sleep config from NVS (defaults: sleep=60s, shutdown=300s)
        int sleep_sec = 60, shutdown_sec = 300;
        {
            nvs_handle_t handle;
            if (nvs_open("sleep_cfg", NVS_READONLY, &handle) == ESP_OK) {
                int32_t val;
                if (nvs_get_i32(handle, "sleep_s", &val) == ESP_OK) sleep_sec = val;
                if (nvs_get_i32(handle, "shut_s", &val) == ESP_OK) shutdown_sec = val;
                nvs_close(handle);
                ESP_LOGI(TAG, "Loaded sleep config: sleep=%ds, shutdown=%ds", sleep_sec, shutdown_sec);
            }
        }

        power_save_timer_ = new PowerSaveTimer(-1, sleep_sec, shutdown_sec);
        g_pst_ptr = power_save_timer_;  // Expose to C interface
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(1);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(TAG, "Shutting down");
            esp_lcd_panel_disp_on_off(panel_, false); //关闭显示
            esp_deep_sleep_start();
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SDA;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SCL;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        // BOOT button: Press-and-hold PTT for walkie-talkie mode
        boot_button_.OnPressDown([this]() {
            power_save_timer_->WakeUp();
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_ && !walkie_call_active_) {
                auto& svc = FriendService::GetInstance();
                if (svc.IsPaired()) {
                    svc.StartWalkieTalkie();
                    walkie_call_active_ = true;
                    SetWalkieStatus("\xc4\x90" "ang n\xc3\xb3i...", 0xff6b6b);
                } else {
                    GetDisplay()->ShowNotification("Ch\u01b0a k\u1ebft b\u1ea1n");
                }
            }
#endif
        });

        boot_button_.OnPressUp([this]() {
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_ && walkie_call_active_) {
                auto& svc = FriendService::GetInstance();
                svc.StopWalkieTalkie();
                walkie_call_active_ = false;
                SetWalkieStatus("S\xe1\xba\xb5n s\xc3\xa0ng", 0xaaaaaa);
                GetDisplay()->SetStatus("\xf0\x9f\x93\xbb B\u1ed9 \u0111\u00e0m s\u1eb5n s\u00e0ng");
                GetDisplay()->SetEmotion("phone");
            }
#endif
        });

        boot_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // App menu open: click = select
            if (app_menu_visible_) {
                AppMenuSelect();
                return;
            }

            // Pomodoro mode: BOOT click = pause/resume
            if (pomodoro_mode_ && pomodoro_) {
                pomodoro_->TogglePause();
                return;
            }

            // Hide clock if visible
            if (clock_display_visible_) {
                ShowClockDisplay(false);
                return;
            }

            // Exit PC Info mode
            if (pc_info_mode_) {
                StopPcInfoMode();
                return;
            }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            // In walkie mode: PTT handled by OnPressDown/OnPressUp, skip click
            if (walkie_mode_) {
                return;
            }
#endif
            
            // Delete confirm dialog: BOOT = confirm delete
            if (delete_confirm_mode_) {
                ExecuteDeleteConfirm();
                return;
            }

            // If in radio selection mode - confirm selection
            if (radio_selection_mode_) {
                RadioSelectionConfirm();
                return;
            }
            
            // If in playlist selection mode - select and play
            if (playlist_selection_mode_) {
                PlaylistSelectCurrent();
                return;
            }
            
            // If in video selection mode - select and play
            if (video_selection_mode_) {
                VideoSelectionConfirm();
                return;
            }

            // If in stream selection mode - select and play
            if (stream_selection_mode_) {
                StreamSelectionConfirm();
                return;
            }

            // If in album selection mode - start slideshow
            if (album_selection_mode_) {
                AlbumSelectCurrent();
                return;
            }

            // If in album slideshow - go back to album selection list
            if (album_slideshow_mode_) {
                StopAlbumSlideshow();
                ShowAlbumSelection();
                return;
            }

            // In radio mode - single click shows station selection
            if (radio_mode_) {
                ESP_LOGI(TAG, "Boot button: show radio station list");
                ShowRadioSelection();
                return;
            }
            
            // In video mode - single click pauses/resumes
            // NOTE: avoid LVGL calls here — video task holds lvgl_port_lock most of the time.
            // Button callbacks execute during the brief periodic unlock window.
            if (minitv_mode_) {
                if (minitv_player_) {
                    if (minitv_player_->GetState() == MiniTvState::PLAYING) {
                        minitv_player_->Pause();
                        ESP_LOGI(TAG, "Video paused via BOOT click");
                    } else if (minitv_player_->GetState() == MiniTvState::PAUSED) {
                        minitv_player_->Resume();
                        ESP_LOGI(TAG, "Video resumed via BOOT click");
                    }
                }
                return;
            }

            // In stream mode - single click stops streaming
            if (stream_mode_) {
                StopStreamMode();
                return;
            }
            
            // Check if streaming music - single click stops it
            int stream_state = StreamPlayer_GetState();
            if (stream_state == 2 || stream_state == 3) {  // BUFFERING=2 or PLAYING=3
                ESP_LOGI(TAG, "Boot button: stopping streaming music");
                StreamPlayer_Stop();
                GetDisplay()->ShowNotification("Da tat nhac");
                auto& app = Application::GetInstance();
                app.SetDeviceState(kDeviceStateIdle);
                return;
            }
            
            // Block AI when in music mode
            if (music_mode_) {
                if (mp3_player_) {
                    // Single click = Pause/Resume when in music mode
                    if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                        mp3_player_->Pause();
                        GetDisplay()->ShowNotification("Paused");
                    } else if (mp3_player_->GetState() == Mp3PlayerState::PAUSED) {
                        mp3_player_->Resume();
                        GetDisplay()->ShowNotification("Playing");
                    }
                }
                return;
            }
            
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        boot_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            // Pomodoro mode: long press = exit back to menu
            if (pomodoro_mode_) {
                ExitPomodoroMode();
                ShowAppMenu();
                return;
            }
            // Long press BOOT = hide selection panels OR show app menu
            if (app_menu_visible_) {
                HideAppMenu();
                return;
            }
            if (radio_selection_mode_) {
                HideRadioSelection();
                return;
            }
            if (video_selection_mode_) {
                HideVideoSelection();
                return;
            }
            if (stream_selection_mode_) {
                HideStreamSelection();
                return;
            }
            if (playlist_selection_mode_) {
                HidePlaylistSelection();
                return;
            }
            if (album_selection_mode_) {
                HideAlbumSelection();
                return;
            }
            if (album_slideshow_mode_) {
                StopAlbumSlideshow();
                return;
            }
            // In video mode: stop video first (lock is held, ShowAppMenu needs LVGL)
            if (minitv_mode_) {
                StopVideoMode();
                return;
            }
            // In stream mode: stop streaming
            if (stream_mode_) {
                StopStreamMode();
                return;
            }
            // Show app menu
            ShowAppMenu();
        });

        boot_button_.OnDoubleClick([this]() {
            power_save_timer_->WakeUp();

            // Double-click BOOT: đóng mọi UI và thoát tất cả ứng dụng đang chạy

            // Đóng app menu nếu đang hiện
            if (app_menu_visible_) HideAppMenu();

            // Đóng các selection UI nếu đang mở
            if (video_selection_mode_) HideVideoSelection();
            if (radio_selection_mode_) HideRadioSelection();
            if (playlist_selection_mode_) HidePlaylistSelection();
            if (stream_selection_mode_) HideStreamSelection();
            if (album_selection_mode_) HideAlbumSelection();
            if (album_slideshow_mode_) StopAlbumSlideshow();

            // Dừng tất cả app đang chạy
            bool any_stopped = false;

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            if (walkie_mode_) {
                ExitWalkieMode();
                any_stopped = true;
            }
#endif
            if (radio_mode_) {
                StopRadio();
                media_cycle_step_ = 0;
                any_stopped = true;
            }
            if (minitv_mode_) {
                StopVideoMode();
                media_cycle_step_ = 0;
                any_stopped = true;
            }
            if (stream_mode_) {
                StopStreamMode();
                any_stopped = true;
            }
            if (music_mode_) {
                StopMusicMode();
                media_cycle_step_ = 0;
                any_stopped = true;
            }
            if (any_stopped || video_selection_mode_ || radio_selection_mode_) {
                ESP_LOGI(TAG, "Double-click BOOT: exited all apps");
            }
        });

        // Volume Up Button - adjust volume in radio mode
        volume_up_button_.OnPressDown([this]() {
            volume_up_pressed_ = true;
        });

        volume_up_button_.OnPressUp([this]() {
            volume_up_pressed_ = false;
        });

        volume_up_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // Suppress Vol Up click if it was held for a combo (Vol+ held + Vol- click)
            if (volume_combo_triggered_) {
                volume_combo_triggered_ = false;
                return;
            }

            // App menu: Vol Up = move down
            if (app_menu_visible_) {
                AppMenuMoveRight();
                return;
            }

            // === COMBO: Vol Down (giữ) + Vol Up (bấm) → bật/tắt Radio ===
            if (volume_down_pressed_) {
                volume_combo_triggered_ = true;  // suppress Vol Down click when released
                if (radio_mode_) {
                    ESP_LOGI(TAG, "[COMBO] Vol Down+Up → Stop Radio");
                    StopRadio();
                    media_cycle_step_ = 0;
                } else {
                    ESP_LOGI(TAG, "[COMBO] Vol Down+Up → Start Radio");
                    if (music_mode_) StopMusicMode();
                    StartRadio(0);
                    media_cycle_step_ = 3;
                }
                return;
            }
            
            // In radio selection mode - scroll up
            if (radio_selection_mode_) {
                RadioSelectionMoveUp();
                return;
            }
            
            // In video selection mode - Vol+ scrolls down
            if (video_selection_mode_) {
                VideoSelectionMoveDown();
                return;
            }

            // In stream selection mode - Vol+ scrolls down
            if (stream_selection_mode_) {
                StreamSelectionMoveDown();
                return;
            }
            
            // In playlist selection mode - Vol+ scrolls down
            if (playlist_selection_mode_) {
                PlaylistMoveDown();
                return;
            }

            // In album selection mode - Vol+ scrolls down
            if (album_selection_mode_) {
                AlbumMoveDown();
                return;
            }

            // In album slideshow mode - Vol+ = next image
            if (album_slideshow_mode_) {
                AlbumNextImage();
                return;
            }

            // All modes (including radio): adjust volume
            {
                auto codec = GetAudioCodec();
                auto volume = codec->output_volume() + 10;
                if (volume > 100) volume = 100;
                codec->SetOutputVolume(volume);
                if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
            }
        });

        volume_up_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            // *** In radio mode - NEXT STATION ***
            if (radio_mode_) {
                RadioPlayer_Next();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string(">> ") + name);
                return;
            }
            // Long press = gradual volume increase
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 5;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
        });

        volume_up_button_.OnLongPressRepeat([this]() {
            // *** In radio mode - keep switching next station ***
            if (radio_mode_) {
                RadioPlayer_Next();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string(">> ") + name);
                vTaskDelay(pdMS_TO_TICKS(300));  // Slow repeat
                return;
            }
            // Continue increasing volume slowly
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 5;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
        });

        volume_up_button_.OnDoubleClick([this]() {
            power_save_timer_->WakeUp();
            // In music mode: double-click = Next track
            if (music_mode_ && mp3_player_) {
                mp3_player_->Next();
                return;
            }
            // Double-click Volume Up = Next track (if not in music mode handled above)
        });

        // Volume Down Button - adjust volume in radio mode
        volume_down_button_.OnPressDown([this]() {
            volume_down_pressed_ = true;
        });

        volume_down_button_.OnPressUp([this]() {
            volume_down_pressed_ = false;
        });

        volume_down_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // App menu: Vol Down = move up
            if (app_menu_visible_) {
                AppMenuMoveLeft();
                return;
            }

            // Pomodoro mode: Vol- click = reset timer
            if (pomodoro_mode_ && pomodoro_) {
                pomodoro_->Reset();
                return;
            }

            // Delete confirm: Vol- = cancel
            if (delete_confirm_mode_) {
                HideDeleteConfirm();
                return;
            }

            // === COMBO: suppress Vol Down click nếu combo vừa được kích hoạt ===
            if (volume_combo_triggered_) {
                volume_combo_triggered_ = false;
                return;
            }

            // === COMBO: Vol Up (giữ) + Vol Down (bấm) → Cycle Repeat Mode ===
            if (volume_up_pressed_ && music_mode_ && mp3_player_) {
                volume_combo_triggered_ = true;
                auto mode = mp3_player_->GetRepeatMode();
                if (mode == Mp3RepeatMode::REPEAT_ALL) {
                    mp3_player_->SetRepeatMode(Mp3RepeatMode::REPEAT_ONE);
                    GetDisplay()->ShowNotification("\xf0\x9f\x94\x82 L\xe1\xba\xb7p 1 b\xc3\xa0i");
                } else if (mode == Mp3RepeatMode::REPEAT_ONE) {
                    mp3_player_->SetRepeatMode(Mp3RepeatMode::SHUFFLE);
                    GetDisplay()->ShowNotification("\xf0\x9f\x94\x80 Ph\xc3\xa1t ng\xe1\xba\xabu nhi\xc3\xaan");
                } else {
                    mp3_player_->SetRepeatMode(Mp3RepeatMode::REPEAT_ALL);
                    GetDisplay()->ShowNotification("\xf0\x9f\x94\x81 L\xe1\xba\xb7p t\xe1\xba\xa5t c\xe1\xba\xa3");
                }
                ESP_LOGI(TAG, "[COMBO] Vol+Down → Repeat mode: %d", (int)mp3_player_->GetRepeatMode());
                return;
            }

            // In radio selection mode - scroll down
            if (radio_selection_mode_) {
                RadioSelectionMoveDown();
                return;
            }
            
            // In video selection mode - Vol- scrolls up
            if (video_selection_mode_) {
                VideoSelectionMoveUp();
                return;
            }

            // In stream selection mode - Vol- scrolls up
            if (stream_selection_mode_) {
                StreamSelectionMoveUp();
                return;
            }
            
            // In playlist selection mode - Vol- scrolls up
            if (playlist_selection_mode_) {
                PlaylistMoveUp();
                return;
            }

            // In album selection mode - Vol- scrolls up
            if (album_selection_mode_) {
                AlbumMoveUp();
                return;
            }

            // In album slideshow mode - Vol- = previous image
            if (album_slideshow_mode_) {
                AlbumPrevImage();
                return;
            }

            // All modes (including radio): adjust volume
            {
                auto codec = GetAudioCodec();
                auto volume = codec->output_volume() - 10;
                if (volume < 0) volume = 0;
                codec->SetOutputVolume(volume);
                if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
            }
        });

        volume_down_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            // *** In radio mode - PREVIOUS STATION ***
            if (radio_mode_) {
                RadioPlayer_Previous();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string("<< ") + name);
                return;
            }
            // Long press = gradual volume decrease
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 5;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
        });

        volume_down_button_.OnLongPressRepeat([this]() {
            // *** In radio mode - keep switching previous station ***
            if (radio_mode_) {
                RadioPlayer_Previous();
                const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                GetDisplay()->ShowNotification(std::string("<< ") + name);
                vTaskDelay(pdMS_TO_TICKS(300));  // Slow repeat
                return;
            }
            // Continue decreasing volume slowly
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 5;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
        });

        volume_down_button_.OnDoubleClick([this]() {
            power_save_timer_->WakeUp();

            // === COMBO: Vol+ held + 2x Vol- = xóa file đang chọn ===
            if (volume_up_pressed_ && (playlist_selection_mode_ || video_selection_mode_ || album_selection_mode_)) {
                volume_combo_triggered_ = true;
                bool is_album = album_selection_mode_;
                bool is_video = video_selection_mode_ && !is_album;
                int idx = is_album ? album_selected_index_ : (is_video ? video_selected_index_ : playlist_selected_index_);
                ShowDeleteConfirm(is_video, idx, is_album);
                return;
            }

            // In music mode: double-click = Previous track
            if (music_mode_ && mp3_player_) {
                mp3_player_->Previous();
                return;
            }
            // Double-click Volume Down — no LED control
        });
    }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
    // ===== Walkie-Talkie UI =====
    void CreateWalkiePanel() {
        if (walkie_panel_) return;

        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        walkie_panel_ = lv_obj_create(screen);
        lv_obj_set_size(walkie_panel_, 240, 240);
        lv_obj_align(walkie_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(walkie_panel_, lv_color_hex(0x0a0a1a), 0);
        lv_obj_set_style_bg_grad_color(walkie_panel_, lv_color_hex(0x0a1a30), 0);
        lv_obj_set_style_bg_grad_dir(walkie_panel_, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(walkie_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(walkie_panel_, 0, 0);
        lv_obj_set_style_radius(walkie_panel_, 0, 0);
        lv_obj_set_style_pad_all(walkie_panel_, 0, 0);
        lv_obj_set_scrollbar_mode(walkie_panel_, LV_SCROLLBAR_MODE_OFF);

        // Title icon + text (larger styling)
        lv_obj_t* title = lv_label_create(walkie_panel_);
        lv_obj_set_style_text_font(title, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x2ecc71), 0);
        lv_obj_set_style_text_letter_space(title, 2, 0);
        lv_label_set_text(title, LV_SYMBOL_CALL " B\xe1\xbb\x99 \xc4\x91\xc3\xa0m");
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

        // Status label (Sẵn sàng / Đang nói / Đang nghe)
        walkie_status_label_ = lv_label_create(walkie_panel_);
        lv_obj_set_style_text_font(walkie_status_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(walkie_status_label_, lv_color_hex(0xcccccc), 0);
        lv_obj_set_style_text_letter_space(walkie_status_label_, 1, 0);
        lv_label_set_text(walkie_status_label_, "S\xe1\xba\xb5n s\xc3\xa0ng");
        lv_obj_align(walkie_status_label_, LV_ALIGN_TOP_MID, 0, 32);

        // Audio waveform bars (wider, taller, more prominent)
        const uint32_t bar_colors[] = {0x2ecc71, 0x27ae60, 0x3498db, 0x2980b9};
        int total_width = WALKIE_BAR_COUNT * 14;
        int start_x = -total_width / 2 + 7;
        for (int i = 0; i < WALKIE_BAR_COUNT; i++) {
            walkie_bars_[i] = lv_obj_create(walkie_panel_);
            lv_obj_set_size(walkie_bars_[i], 10, 6);
            lv_obj_set_style_bg_color(walkie_bars_[i], lv_color_hex(bar_colors[i % 4]), 0);
            lv_obj_set_style_bg_opa(walkie_bars_[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(walkie_bars_[i], 0, 0);
            lv_obj_set_style_radius(walkie_bars_[i], 4, 0);
            lv_obj_set_style_pad_all(walkie_bars_[i], 0, 0);
            lv_obj_set_scrollbar_mode(walkie_bars_[i], LV_SCROLLBAR_MODE_OFF);
            lv_obj_set_style_shadow_color(walkie_bars_[i], lv_color_hex(bar_colors[i % 4]), 0);
            lv_obj_set_style_shadow_width(walkie_bars_[i], 6, 0);
            lv_obj_set_style_shadow_spread(walkie_bars_[i], 1, 0);
            lv_obj_set_style_shadow_opa(walkie_bars_[i], LV_OPA_50, 0);
            lv_obj_align(walkie_bars_[i], LV_ALIGN_CENTER, start_x + i * 14, 30);
            walkie_bar_heights_[i] = 6;
        }

        // Hint at bottom
        walkie_hint_label_ = lv_label_create(walkie_panel_);
        lv_obj_set_style_text_font(walkie_hint_label_, &font_vietnamese_16, 0);
        lv_obj_set_style_text_color(walkie_hint_label_, lv_color_hex(0x556688), 0);
        lv_label_set_text(walkie_hint_label_, "Gi\xe1\xbb\xaf BOOT \xc4\x91\xe1\xbb\x83 n\xc3\xb3i | 2x tho\xc3\xa1t");
        lv_obj_align(walkie_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -10);

        lvgl_port_unlock();

        // Animation timer (50ms for smooth waveform)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            self->UpdateWalkieBars();
        };
        timer_args.arg = this;
        timer_args.name = "walkie_anim";
        esp_timer_create(&timer_args, &walkie_anim_timer_);
    }

    void UpdateWalkieBars() {
        if (!walkie_panel_) return;

        // Prevent power save sleep while in walkie mode
        power_save_timer_->WakeUp();

        float energy = 0.5f;  // stub: no LED driver
        bool active = walkie_call_active_;

        lvgl_port_lock(0);
        for (int i = 0; i < WALKIE_BAR_COUNT; i++) {
            if (!walkie_bars_[i]) continue;

            int target_height;
            if (active && energy > 0.01f) {
                // Active speaking: bars react to audio (taller effect)
                int base = (int)(12 + energy * 130);
                int variation = (int)((NextRandom() % 40) - 20);
                float pos_factor = 1.0f - 0.35f * abs(i - WALKIE_BAR_COUNT / 2) / (float)(WALKIE_BAR_COUNT / 2);
                target_height = (int)((base + variation) * pos_factor);
                if (target_height < 6) target_height = 6;
                if (target_height > 130) target_height = 130;
            } else if (active) {
                // Active but low/no audio
                target_height = 6 + (NextRandom() % 18);
            } else {
                // Idle: gentle breathing effect
                int breath = 6 + (NextRandom() % 10);
                target_height = breath;
            }

            // Smooth interpolation
            walkie_bar_heights_[i] = (walkie_bar_heights_[i] * 2 + target_height) / 3;

            lv_obj_set_height(walkie_bars_[i], walkie_bar_heights_[i]);
            int total_width = WALKIE_BAR_COUNT * 14;
            int start_x = -total_width / 2 + 7;
            lv_obj_align(walkie_bars_[i], LV_ALIGN_CENTER, start_x + i * 14, 30);
        }
        lvgl_port_unlock();
    }

    void ShowWalkiePanel() {
        if (!walkie_panel_) CreateWalkiePanel();
        if (!walkie_panel_) return;

        lvgl_port_lock(0);
        lv_obj_remove_flag(walkie_panel_, LV_OBJ_FLAG_HIDDEN);
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();

        // Start animation
        if (walkie_anim_timer_) {
            esp_timer_start_periodic(walkie_anim_timer_, 80000);  // 80ms
        }
    }

    void HideWalkiePanel() {
        if (walkie_anim_timer_) esp_timer_stop(walkie_anim_timer_);

        if (walkie_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(walkie_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
        }
    }

    void SetWalkieStatus(const char* status, uint32_t color) {
        if (!walkie_status_label_) return;
        lvgl_port_lock(0);
        lv_label_set_text(walkie_status_label_, status);
        lv_obj_set_style_text_color(walkie_status_label_, lv_color_hex(color), 0);
        lvgl_port_unlock();
    }

    void EnterWalkieMode() {
        if (walkie_mode_) return;

        // Exit other modes if active
        if (music_mode_) StopMusicMode();
        if (radio_mode_) StopRadio();

        walkie_mode_ = true;
        walkie_call_active_ = false;

        auto& svc = FriendService::GetInstance();

        // Auto-enable Friend Connect if not enabled
        if (!svc.IsEnabled()) {
            svc.SetEnabled(true);
        }

        // Ensure audio codec is set for walkie-talkie
        svc.SetAudioCodecForWalkie(GetAudioCodec());

        // Auto start pairing if not paired
        if (!svc.IsPaired() && !svc.IsPairing()) {
            svc.StartPairing(120);
        }

        auto display = GetDisplay();
        display->SetStatus("\xf0\x9f\x93\xbb B\u1ed9 \u0111\u00e0m s\u1eb5n s\u00e0ng");
        display->SetEmotion("phone");
        display->ShowNotification("Ch\u1ebf \u0111\u1ed9 b\u1ed9 \u0111\u00e0m ON");
        ShowWalkiePanel();
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
        ESP_LOGI(TAG, "Entered walkie-talkie mode");
    }

    void ExitWalkieMode() {
        if (!walkie_mode_) return;

        auto& svc = FriendService::GetInstance();

        // Stop call if active
        if (walkie_call_active_) {
            svc.StopWalkieTalkie();
            walkie_call_active_ = false;
        }

        walkie_mode_ = false;

        HideWalkiePanel();

        auto display = GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->ShowNotification("Tắt bộ đàm");
        ESP_LOGI(TAG, "Exited walkie-talkie mode");
    }
#endif

    void StartMusicMode(bool from_llm = false, bool show_playlist_first = false) {
        if (music_mode_) return;
        if (!sd_card_mounted_) {
            GetDisplay()->ShowNotification("SD card not found!");
            ESP_LOGW(TAG, "Cannot enter music mode - SD card not mounted");
            return;
        }
        if (minitv_mode_) StopVideoMode();
        if (stream_mode_) StopStreamMode();
        music_mode_ = true;
        {
            // Only stop AI chat if NOT called from LLM tool (to avoid conflict)
            if (!from_llm) {
                auto& app = Application::GetInstance();
                if (app.GetDeviceState() == kDeviceStateListening || 
                    app.GetDeviceState() == kDeviceStateSpeaking) {
                    ESP_LOGI(TAG, "Stopping AI chat before starting music...");
                    app.ToggleChatState();
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
            }
            
            if (!mp3_player_) {
                mp3_player_ = new Mp3Player(GetAudioCodec());
                g_sd_player = mp3_player_;
            }
            // Always set callbacks (override webserver callbacks if player was created there)
            mp3_player_->OnTrackChanged([this](const std::string& track) {
                size_t pos = track.find_last_of("/");
                std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
                GetDisplay()->ShowNotification(name);
                // Note: track path saved to NVS in StopMusicMode()
                // Cannot write NVS here - callback runs on PSRAM-stack player task
            });
            mp3_player_->OnPlaybackFinished([this]() {
                ESP_LOGI(TAG, "[CB-MUSIC] OnPlaybackFinished fired! music_mode_=%d, mp3_player_=%p",
                         (int)music_mode_, (void*)mp3_player_);
                if (music_mode_) {
                    auto mode = mp3_player_->GetRepeatMode();
                    int idx = mp3_player_->GetCurrentIndex();
                    int total = mp3_player_->GetPlaylistSize();
                    ESP_LOGI(TAG, "[CB-MUSIC] repeat_mode=%d, current_index=%d/%d, track=%s",
                             (int)mode, idx, total, mp3_player_->GetCurrentTrack().c_str());
                    if (mode == Mp3RepeatMode::REPEAT_ONE) {
                        ESP_LOGI(TAG, "[CB-MUSIC] REPEAT_ONE: replaying track %d", idx);
                        mp3_player_->PlayAt(idx);
                    } else if (mode == Mp3RepeatMode::REPEAT_ALL || mode == Mp3RepeatMode::SHUFFLE) {
                        ESP_LOGI(TAG, "[CB-MUSIC] %s: calling Next()", mode == Mp3RepeatMode::SHUFFLE ? "SHUFFLE" : "REPEAT_ALL");
                        mp3_player_->Next();
                    } else {
                        // OFF mode: advance but stop at end
                        if (idx + 1 < total) {
                            ESP_LOGI(TAG, "[CB-MUSIC] OFF: advancing to next (%d/%d)", idx + 1, total);
                            mp3_player_->Next();
                        } else {
                            ESP_LOGI(TAG, "[CB-MUSIC] OFF: playlist finished, stopping");
                        }
                    }
                } else {
                    ESP_LOGW(TAG, "[CB-MUSIC] music_mode_ is FALSE — callback skipped!");
                }
            });
            mp3_player_->OnError([this](const std::string& error) {
                ESP_LOGE(TAG, "Music error: %s", error.c_str());
                if (error == "Too many failures") {
                    music_mode_ = false;
                    GetDisplay()->ShowNotification("Music Error");
                }
            });

            ESP_LOGI(TAG, "Scanning for MP3 files...");
            int count = mp3_player_->ScanDirectory(SDCARD_MOUNT_POINT);
            if (count > 0) {
                GetDisplay()->ShowNotification("Music: " + std::to_string(count) + " files");
                // Show playlist selection if requested (from app menu)
                if (show_playlist_first) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    ShowPlaylistSelection();
                }
                // Don't auto-play if called from LLM (delayed playback handled separately)
                else if (!from_llm) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    // Resume from last saved track path if available
                    int resume_index = -1;
                    nvs_handle_t nvs;
                    if (nvs_open("sd_music", NVS_READONLY, &nvs) == ESP_OK) {
                        size_t len = 0;
                        if (nvs_get_str(nvs, "last_path", NULL, &len) == ESP_OK && len > 0 && len < 512) {
                            char* buf = (char*)malloc(len);
                            if (buf && nvs_get_str(nvs, "last_path", buf, &len) == ESP_OK) {
                                std::string saved_path(buf);
                                // Find this path in the current playlist
                                for (int i = 0; i < count; i++) {
                                    if (mp3_player_->GetPlaylistEntry(i) == saved_path) {
                                        resume_index = i;
                                        break;
                                    }
                                }
                                ESP_LOGI(TAG, "Saved track path: %s → index %d", buf, resume_index);
                            }
                            free(buf);
                        }
                        nvs_close(nvs);
                    }
                    if (resume_index >= 0) {
                        ESP_LOGI(TAG, "Resuming SD music at track %d", resume_index);
                        mp3_player_->PlayAt(resume_index);
                    } else {
                        mp3_player_->PlayAt(0);
                    }
                }
            } else {
                GetDisplay()->ShowNotification("No MP3 files");
                ESP_LOGW(TAG, "No MP3 files found in %s", SDCARD_MOUNT_POINT);
                music_mode_ = false;
            }
        }
    }

    void StopMusicMode() {
        if (!music_mode_) return;
        music_mode_ = false;
        if (mp3_player_) {
            // Save current track path to NVS before stopping
            // (safe here - runs on internal RAM stack, not PSRAM player task)
            const std::string& track = mp3_player_->GetCurrentTrack();
            if (!track.empty()) {
                nvs_handle_t nvs;
                if (nvs_open("sd_music", NVS_READWRITE, &nvs) == ESP_OK) {
                    nvs_set_str(nvs, "last_path", track.c_str());
                    nvs_commit(nvs);
                    nvs_close(nvs);
                    ESP_LOGI(TAG, "Saved last track: %s", track.c_str());
                }
            }
            mp3_player_->Stop();
            // Restore webserver-style callbacks (no music_mode_ gate)
            // so repeat mode works from web UI after exiting music mode
            mp3_player_->OnTrackChanged([this](const std::string& track) {
                size_t pos = track.find_last_of("/");
                std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
                GetDisplay()->ShowNotification(name);
            });
            mp3_player_->OnPlaybackFinished([this]() {
                ESP_LOGI(TAG, "[CB-WEB] OnPlaybackFinished fired! mp3_player_=%p", (void*)mp3_player_);
                if (mp3_player_) {
                    auto mode = mp3_player_->GetRepeatMode();
                    int idx = mp3_player_->GetCurrentIndex();
                    int total = mp3_player_->GetPlaylistSize();
                    ESP_LOGI(TAG, "[CB-WEB] repeat_mode=%d, current_index=%d/%d", (int)mode, idx, total);
                    if (mode == Mp3RepeatMode::REPEAT_ONE) {
                        ESP_LOGI(TAG, "[CB-WEB] REPEAT_ONE: replaying track %d", idx);
                        mp3_player_->PlayAt(mp3_player_->GetCurrentIndex());
                    } else if (mode == Mp3RepeatMode::REPEAT_ALL || mode == Mp3RepeatMode::SHUFFLE) {
                        ESP_LOGI(TAG, "[CB-WEB] %s: calling Next()", mode == Mp3RepeatMode::SHUFFLE ? "SHUFFLE" : "REPEAT_ALL");
                        mp3_player_->Next();
                    } else {
                        if (idx + 1 < total) {
                            ESP_LOGI(TAG, "[CB-WEB] OFF: advancing to next (%d/%d)", idx + 1, total);
                            mp3_player_->Next();
                        } else {
                            ESP_LOGI(TAG, "[CB-WEB] OFF: playlist finished, stopping");
                        }
                    }
                } else {
                    ESP_LOGW(TAG, "[CB-WEB] mp3_player_ is NULL!");
                }
            });
        }
        GetDisplay()->ShowNotification("Music OFF");
    }

    void ToggleMusicMode() {
        if (music_mode_) {
            StopMusicMode();
        } else {
            StartMusicMode();
        }
    }

    void InitializeSt7789Display() {
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS;
        io_config.dc_gpio_num = DISPLAY_DC;
        io_config.spi_mode = 3;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io_));

        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RES;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, true));

        display_ = new SpiLcdDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, 
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeMusicTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool(
            "self.music.control",
            "Nhạc SD card. action:play/stop/next/previous/pause/resume.",
            PropertyList({
                Property("action", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action = properties["action"].value<std::string>();
                ESP_LOGI(TAG, "Music tool action: %s", action.c_str());
                
                if (action == "play") {
                    if (music_mode_) {
                        return std::string("Đang phát nhạc rồi");
                    }
                    // Called from LLM - delay music start until after LLM finishes speaking
                    StartMusicMode(true);  // from_llm = true
                    if (music_mode_) {
                        int count = mp3_player_ ? mp3_player_->GetPlaylistSize() : 0;
                        // Delay actual playback to avoid conflict with LLM speaking
                        xTaskCreateWithCaps([](void* arg) {
                            auto* player = static_cast<Mp3Player*>(arg);
                            // Wait for LLM to finish speaking
                            vTaskDelay(pdMS_TO_TICKS(3000));
                            if (player) {
                                player->Next();
                            }
                            vTaskDeleteWithCaps(NULL);
                        }, "music_delay", 2048, mp3_player_, 2, nullptr, MALLOC_CAP_SPIRAM);
                        return std::string("Đã bật nhạc, tìm thấy " + std::to_string(count) + " bài hát. Nhạc sẽ bắt đầu sau vài giây.");
                    } else {
                        return std::string("Không thể phát nhạc. Kiểm tra thẻ nhớ SD");
                    }
                } else if (action == "stop") {
                    StopMusicMode();
                    return std::string("Đã tắt nhạc");
                } else if (action == "next") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Next();
                    return std::string("Đã chuyển bài tiếp theo");
                } else if (action == "previous") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Previous();
                    return std::string("Đã chuyển bài trước");
                } else if (action == "pause") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Pause();
                    return std::string("Đã tạm dừng nhạc");
                } else if (action == "resume") {
                    if (!music_mode_ || !mp3_player_) {
                        return std::string("Chưa bật nhạc");
                    }
                    mp3_player_->Resume();
                    return std::string("Đã tiếp tục phát nhạc");
                } else {
                    return std::string("Hành động không hợp lệ: " + action);
                }
            }
        );
        
        // MCP tool for YouTube/online music streaming (includes stop action)
        mcp_server.AddTool(
            "self.music.stream",
            "Nhạc online. action:play/stop. song:tên bài. artist:ca sĩ.",
            PropertyList({
                Property("action", kPropertyTypeString, std::string("play")),
                Property("song", kPropertyTypeString, std::string("")),
                Property("artist", kPropertyTypeString, std::string("")),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action = "play";
                try { action = properties["action"].value<std::string>(); } catch(...) {}

                if (action == "stop") {
                    int state = StreamPlayer_GetState();
                    if (state == 0) {
                        return std::string("Không có nhạc đang phát");
                    }
                    StreamPlayer_Stop();
                    return std::string("Đã dừng phát nhạc");
                }

                std::string song, artist;
                try { song = properties["song"].value<std::string>(); } catch(...) {}
                try { artist = properties["artist"].value<std::string>(); } catch(...) {}
                
                if (song.empty()) {
                    return std::string("Vui lòng nhập tên bài hát");
                }
                
                ESP_LOGI(TAG, "MCP stream music: song='%s' artist='%s'", song.c_str(), artist.c_str());
                
                // Stop any current streaming first
                int prev_state = StreamPlayer_GetState();
                ESP_LOGI(TAG, "MCP stream: prev state=%d, stopping...", prev_state);
                StreamPlayer_Stop();
                
                // Check free heap before creating task
                ESP_LOGI(TAG, "MCP stream: free heap=%lu, free PSRAM=%lu",
                         (unsigned long)esp_get_free_heap_size(),
                         (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                
                // Start streaming in background using PSRAM stack (internal SRAM too low for xTaskCreate)
                // Free previous task resources if any
                static StackType_t* s_stream_start_stack = nullptr;
                static StaticTask_t* s_stream_start_tcb = nullptr;
                if (s_stream_start_stack) { heap_caps_free(s_stream_start_stack); s_stream_start_stack = nullptr; }
                if (s_stream_start_tcb) { heap_caps_free(s_stream_start_tcb); s_stream_start_tcb = nullptr; }
                
                const size_t STREAM_START_STACK = 8192;
                s_stream_start_stack = (StackType_t*)heap_caps_malloc(STREAM_START_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                s_stream_start_tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                
                if (!s_stream_start_stack || !s_stream_start_tcb) {
                    ESP_LOGE(TAG, "MCP stream: FAILED to alloc PSRAM stack/TCB");
                    if (s_stream_start_stack) { heap_caps_free(s_stream_start_stack); s_stream_start_stack = nullptr; }
                    if (s_stream_start_tcb) { heap_caps_free(s_stream_start_tcb); s_stream_start_tcb = nullptr; }
                    return std::string("Lỗi: không đủ bộ nhớ phát nhạc");
                }
                
                auto* params = new std::pair<std::string, std::string>(song, artist);
                TaskHandle_t task = xTaskCreateStaticPinnedToCore([](void* arg) {
                    auto* p = static_cast<std::pair<std::string, std::string>*>(arg);
                    std::string s = p->first;
                    std::string a = p->second;
                    delete p;
                    
                    // Force AI back to idle before starting stream
                    {
                        auto& app = Application::GetInstance();
                        auto state = app.GetDeviceState();
                        if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
                            ESP_LOGI("StreamStart", "Stopping AI chat -> idle");
                            app.ToggleChatState();
                            vTaskDelay(pdMS_TO_TICKS(500));
                        }
                    }
                    
                    ESP_LOGI("StreamStart", "Background task: calling SearchAndPlay('%s','%s')", s.c_str(), a.c_str());
                    int ret = StreamPlayer_SearchAndPlay(s.c_str(), a.c_str());
                    ESP_LOGI("StreamStart", "Background task: SearchAndPlay returned %d, state=%d", ret, StreamPlayer_GetState());
                    vTaskDelete(NULL);
                }, "stream_start", STREAM_START_STACK, params, 3, s_stream_start_stack, s_stream_start_tcb, 1);
                
                if (!task) {
                    ESP_LOGE(TAG, "MCP stream: FAILED to create stream_start task!");
                    delete params;
                    heap_caps_free(s_stream_start_stack); s_stream_start_stack = nullptr;
                    heap_caps_free(s_stream_start_tcb); s_stream_start_tcb = nullptr;
                    return std::string("Lỗi: không tạo được task phát nhạc");
                }
                ESP_LOGI(TAG, "MCP stream: task created OK (PSRAM stack, core 1)");
                
                return std::string("OK, đang phát: " + song);
            }
        );
        
        // MCP tool for radio control
        mcp_server.AddTool(
            "self.radio.control",
            "Radio. action:play/stop/next/previous/list. station:số đài 0-11.",
            PropertyList({
                Property("action", kPropertyTypeString),
                Property("station", kPropertyTypeInteger),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action;
                try { action = properties["action"].value<std::string>(); } catch(...) {}
                
                if (action == "play") {
                    int station = 0;
                    try { station = properties["station"].value<int>(); } catch(...) {}
                    if (station < 0 || station >= RadioPlayer_GetStationCount()) station = 0;
                    StartRadio(station);
                    const char* name = RadioPlayer_GetStationName(station);
                    return std::string("Đang phát radio: ") + name;
                } else if (action == "stop") {
                    StopRadio();
                    return std::string("Đã tắt radio");
                } else if (action == "next") {
                    if (!radio_mode_) {
                        StartRadio(0);
                        return std::string("Đã bật radio: ") + RadioPlayer_GetStationName(0);
                    }
                    RadioPlayer_Next();
                    return std::string("Đài tiếp: ") + RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                } else if (action == "previous") {
                    if (!radio_mode_) return std::string("Radio chưa bật");
                    RadioPlayer_Previous();
                    return std::string("Đài trước: ") + RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
                } else if (action == "list") {
                    std::string list = "Danh sách đài:\n";
                    for (int i = 0; i < RadioPlayer_GetStationCount(); i++) {
                        list += std::to_string(i) + ": " + RadioPlayer_GetStationName(i) + "\n";
                    }
                    return list;
                } else {
                    return std::string("Hành động không hợp lệ: " + action);
                }
            }
        );
    }

    void InitializeSdCard() {
#ifdef SDCARD_SPI_CS
        ESP_LOGI(TAG, "Initializing SD card...");
        
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SDCARD_SPI_HOST;
        
        spi_bus_config_t bus_cfg = {
            .mosi_io_num = SDCARD_SPI_MOSI,
            .miso_io_num = SDCARD_SPI_MISO,
            .sclk_io_num = SDCARD_SPI_SCLK,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = 4000,
        };
        esp_err_t ret = spi_bus_initialize((spi_host_device_t)SDCARD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to initialize SPI bus for SD card: %s", esp_err_to_name(ret));
            return;
        }

        sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot_config.gpio_cs = SDCARD_SPI_CS;
        slot_config.host_id = (spi_host_device_t)SDCARD_SPI_HOST;

        esp_vfs_fat_sdmmc_mount_config_t mount_config = {
            .format_if_mount_failed = false,
            .max_files = 10,
            .allocation_unit_size = 0,
            .disk_status_check_enable = true,
        };
        sdmmc_card_t* card;
        ret = esp_vfs_fat_sdspi_mount(SDCARD_MOUNT_POINT, &host, &slot_config, &mount_config, &card);
        if (ret == ESP_OK) {
            sdmmc_card_print_info(stdout, card);
            ESP_LOGI(TAG, "SD card mounted at %s", SDCARD_MOUNT_POINT);
            sd_card_mounted_ = true;
            g_sd_mounted = true;
        } else {
            ESP_LOGW(TAG, "Failed to mount SD card: %s", esp_err_to_name(ret));
            sd_card_mounted_ = false;
            g_sd_mounted = false;
        }
#else
        ESP_LOGI(TAG, "SD card disabled");
        sd_card_mounted_ = false;
#endif
    }

public:
    // Album display control (called from extern "C" webserver interface)
    void AlbumWebStart(int index, bool auto_advance, int interval_ms) {
        album_auto_advance_ = auto_advance;
        album_slide_interval_ms_ = (interval_ms > 0) ? interval_ms : 5000;
        int count = (int)album_image_list_.size();
        int start = (index >= 0 && index < count) ? index : 0;
        StartAlbumSlideshow(start);
    }
    void AlbumWebStop()        { StopAlbumSlideshow(); }
    void AlbumWebNext()        { AlbumNextImage(); }
    void AlbumWebPrev()        { AlbumPrevImage(); }
    void AlbumWebGoto(int idx) { AlbumGotoImage(idx); }
    int  AlbumWebIsActive() const { return album_slideshow_mode_ ? 1 : 0; }
    int  AlbumWebGetIndex() const { return album_slideshow_index_; }
    int  AlbumWebGetCount() const { return (int)album_image_list_.size(); }

    // Play a specific AVI file via web request (uses minitv_player_)
    int PlayVideoFromWeb(const char* path) {
        if (mp3_player_) mp3_player_->Stop();
        StreamPlayer_Stop();

        // Initialize minitv_player_ if not yet done
        if (!minitv_player_) {
            minitv_player_ = new MiniTvPlayer(panel_, GetAudioCodec(), 240, 240);
            minitv_player_->SetRepeatMode(MiniTvRepeatMode::OFF);
            minitv_player_->OnDisplayAcquire([]() { lvgl_port_stop(); });
            minitv_player_->OnDisplayRelease([]() {
                lvgl_port_resume();
                lvgl_port_lock(0);
                lv_obj_invalidate(lv_screen_active());
                lvgl_port_unlock();
            });
            minitv_player_->OnPlaybackFinished([this]() { StopVideoMode(); });
            minitv_player_->OnError([this](const std::string& err) {
                ESP_LOGE(TAG, "VideoWeb error: %s", err.c_str());
                StopVideoMode();
            });
        }

        minitv_mode_ = true;
        minitv_player_->Play(std::string(path), "");
        return 1;
    }

    void VideoWebStop() { StopVideoMode(); }

    // Public accessor for panel (used by extern "C" Board_ShowImage)
    esp_lcd_panel_handle_t GetPanel() const { return panel_; }

    // Video stream control (called from extern "C" for MCP tool access)
    void VideoInitStreamMiniTv(const std::string& server_url) {
        if (!stream_minitv_) {
            stream_minitv_ = new StreamMiniTv(panel_, GetAudioCodec(), 240, 240);
            stream_minitv_->OnDisplayAcquire([]() {
                lvgl_port_stop();
            });
            stream_minitv_->OnDisplayRelease([]() {
                lvgl_port_resume();
                lvgl_port_lock(0);
                lv_obj_invalidate(lv_screen_active());
                lvgl_port_unlock();
            });
            auto* self = this;
            stream_minitv_->OnPlaybackFinished([self]() {
                ESP_LOGI(TAG, "Video stream playback finished");
                self->StopStreamMode();
            });
            stream_minitv_->OnError([self](const std::string& e) {
                ESP_LOGE(TAG, "Video stream error: %s", e.c_str());
                self->StopStreamMode();
            });
        }
        stream_minitv_->SetServerUrl(server_url);
    }
    int VideoFetchChannels() {
        return stream_minitv_ ? stream_minitv_->FetchChannels() : 0;
    }
    void VideoPlayChannel(int ch) { PlayStreamChannel(ch); }
    void VideoStopStream()        { StopStreamMode(); }
    bool VideoIsPlaying() const   { return stream_mode_; }

    XINGZHI_CUBE_1_54TFT_WIFI() :
        boot_button_(BOOT_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        g_board_instance = this;
        InitializePowerManager();
        InitializePowerSaveTimer();
        InitializeSpi();
        InitializeButtons();
        InitializeSt7789Display();
        InitializeSdCard();
        InitializeMusicTools();
        InitializeMcpTools();
        InitializeOttoController();
        RegisterWifiEventHandler();
        SetupNetworkCallback();
        GetBacklight()->RestoreBrightness();
        // Create music display overlay and start periodic update timer
        CreateMusicDisplay();
        StartMusicDisplayTimer();
        // Create clock display overlay and start periodic update timer
        CreateClockDisplay();
        StartClockDisplayTimer();
    }

    void InitializeMcpTools() {
        RegisterPcInfoMcpTool();
        RegisterTelegramMcpTools();
    }

    void StartRobotWebserver() {
        if (robot_webserver_) {
            ESP_LOGW(TAG, "Robot webserver already running");
            return;
        }
        robot_webserver_ = webserver_start();
        if (robot_webserver_) {
            ESP_LOGI(TAG, "Robot webserver started on port 80");
            // Initialize stream player for music streaming
            StreamPlayer_Init(GetAudioCodec());
            // Initialize radio player
            RadioPlayer_Init(GetAudioCodec());
            // Initialize SD player for web UI access
            if (sd_card_mounted_ && !mp3_player_) {
                mp3_player_ = new Mp3Player(GetAudioCodec());
                g_sd_player = mp3_player_;
                mp3_player_->OnTrackChanged([this](const std::string& track) {
                    size_t pos = track.find_last_of("/");
                    std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
                    GetDisplay()->ShowNotification(name);
                    // Note: track index saved to NVS in StopMusicMode()
                    // Cannot write NVS here - callback runs on PSRAM-stack player task
                });
                mp3_player_->OnPlaybackFinished([this]() {
                    // Auto-play next respecting repeat mode
                    ESP_LOGI(TAG, "[CB-INIT] OnPlaybackFinished fired! mp3_player_=%p", (void*)mp3_player_);
                    if (mp3_player_) {
                        auto mode = mp3_player_->GetRepeatMode();
                        int idx = mp3_player_->GetCurrentIndex();
                        int total = mp3_player_->GetPlaylistSize();
                        ESP_LOGI(TAG, "[CB-INIT] repeat_mode=%d, current_index=%d/%d", (int)mode, idx, total);
                        if (mode == Mp3RepeatMode::REPEAT_ONE) {
                            ESP_LOGI(TAG, "[CB-INIT] REPEAT_ONE: replaying track %d", idx);
                            mp3_player_->PlayAt(mp3_player_->GetCurrentIndex());
                        } else if (mode == Mp3RepeatMode::REPEAT_ALL || mode == Mp3RepeatMode::SHUFFLE) {
                            ESP_LOGI(TAG, "[CB-INIT] %s: calling Next()", mode == Mp3RepeatMode::SHUFFLE ? "SHUFFLE" : "REPEAT_ALL");
                            mp3_player_->Next();
                        } else {
                            // OFF mode: advance but stop at end
                            if (idx + 1 < total) {
                                ESP_LOGI(TAG, "[CB-INIT] OFF: advancing to next (%d/%d)", idx + 1, total);
                                mp3_player_->Next();
                            } else {
                                ESP_LOGI(TAG, "[CB-INIT] OFF: playlist finished, stopping");
                            }
                        }
                    } else {
                        ESP_LOGW(TAG, "[CB-INIT] mp3_player_ is NULL!");
                    }
                });
                mp3_player_->OnError([this](const std::string& error) {
                    ESP_LOGE(TAG, "SD Music error: %s", error.c_str());
                });
                // Pre-scan playlist
                mp3_player_->ScanDirectory(SDCARD_MOUNT_POINT);
                ESP_LOGI(TAG, "SD player ready: %d files", mp3_player_->GetPlaylistSize());
            }
        }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        // Ensure Friend Connect callbacks (including on_action_cb_) are always registered
        // before HTTP requests are served, even if WIFI_EVENT_STA_START fired late/early.
        InitializeFriendConnect();

        // Register HTTP routes if webserver is up.
        if (robot_webserver_) {
            RegisterFriendConnectRoutes(robot_webserver_);
            ESP_LOGI(TAG, "Friend Connect routes registered — access at http://<IP>/friend");
        }
#endif
        // Register Telegram config web UI
        if (robot_webserver_) {
            RegisterTelegramRoutes(robot_webserver_);
            // Start background polling so incoming Telegram messages are forwarded to the AI
            TelegramStartPolling();
        }
    }

#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
    // Called as soon as the WiFi driver starts (STA or AP mode).
    // Initializes ESP-NOW so walkie-talkie works even without internet.
    void InitializeFriendConnect() {
        auto& friend_svc = FriendService::GetInstance();
        friend_svc.Initialize();

        // Always set codec, even if Initialize() returned early (disabled state).
        // When enabled later via EnterWalkieMode(), the codec will already be in place.
        friend_svc.SetAudioCodecForWalkie(GetAudioCodec());

        friend_svc.SetOnEmojiCallback([this](const std::string& emotion) {
            GetDisplay()->SetEmotion(emotion.c_str());
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        });

        friend_svc.SetOnTextCallback([this](const std::string& text) {
            GetDisplay()->ShowNotification(text);
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        });

        friend_svc.SetOnPairCallback([this](bool success, const std::string& name) {
            if (success) {
                GetDisplay()->ShowNotification("Đã kết bạn: " + name);
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
            }
        });
        friend_svc.SetOnUnpairCallback([this]() {
            GetDisplay()->ShowNotification("Bạn bè đã hủy kết bạn");
        });

        friend_svc.SetOnStatusCallback([this](bool online) {
            GetDisplay()->ShowNotification(online ? "Bạn bè online!" : "Bạn bè offline");
        });

        friend_svc.SetOnWalkieCallback([this](bool active) {
            if (!active && walkie_mode_ && !walkie_call_active_) {
                GetDisplay()->SetStatus("\xf0\x9f\x93\xbb B\u1ed9 \u0111\u00e0m s\u1eb5n s\u00e0ng");
                GetDisplay()->SetEmotion("phone");
            }
        });

        friend_svc.SetOnActionCallback([](uint8_t action_id, int steps, int speed, int direction, int amount) {
            (void)action_id; (void)steps; (void)speed; (void)direction; (void)amount;
        });

        ESP_LOGI(TAG, "Friend Connect (ESP-NOW) initialized — walkie-talkie ready (offline capable)");
    }
#endif

    static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                   int32_t event_id, void* event_data) {
        auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
        if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
            ESP_LOGI(TAG, "WiFi connected, starting robot webserver...");
            self->StartRobotWebserver();
        } else if (event_base == WIFI_EVENT &&
                   (event_id == WIFI_EVENT_STA_START || event_id == WIFI_EVENT_AP_START)) {
            // WiFi driver is up — initialize ESP-NOW for offline walkie-talkie
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
            ESP_LOGI(TAG, "WiFi driver started, initializing Friend Connect (ESP-NOW)...");
            self->InitializeFriendConnect();
#endif
        }
    }

    void RegisterWifiEventHandler() {
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, this);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, &wifi_event_handler, this);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_START, &wifi_event_handler, this);
    }

    void SetupNetworkCallback() {
        // Get the existing callback if any
        auto parent_callback = network_event_callback_;
        
        // Set our callback that wraps the parent
        SetNetworkEventCallback([this, parent_callback](NetworkEvent event, const std::string& data) {
            // Call parent callback if it exists
            if (parent_callback) {
                parent_callback(event, data);
            }
            
            // Start webserver when network connected
            if (event == NetworkEvent::Connected) {
                ESP_LOGI(TAG, "Network callback: Connected event received, starting webserver...");
                StartRobotWebserver();
            }
        });
        
        // Also create a delayed task to ensure webserver starts even if callback missed
        // NOTE: Must use internal SRAM stack — webserver init does NVS/SPI flash reads
        xTaskCreate([](void* arg) {
            auto* self = static_cast<XINGZHI_CUBE_1_54TFT_WIFI*>(arg);
            // Wait up to 30 seconds for WiFi to get IP, polling every 2s
            for (int i = 0; i < 15; i++) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                if (self->robot_webserver_) {
                    ESP_LOGI(TAG, "Webserver already started by event callback");
                    vTaskDelete(NULL);
                    return;
                }
                // Check if WiFi station has an IP address
                esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                if (netif) {
                    esp_netif_ip_info_t ip_info;
                    if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                        ESP_LOGI(TAG, "Delayed check: WiFi has IP, starting webserver...");
                        self->StartRobotWebserver();
                        vTaskDelete(NULL);
                        return;
                    }
                }
            }
            ESP_LOGW(TAG, "Delayed webserver check: WiFi not connected after 30s, giving up");
            vTaskDelete(NULL);
        }, "web_start", 4096, this, 1, nullptr);
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &audio_codec;
    }

    virtual bool IsMusicPlaying() override {
        // Check SD card player
        if (mp3_player_ && mp3_player_->GetState() != Mp3PlayerState::STOPPED) return true;
        // Check streaming player  
        int stream_state = StreamPlayer_GetState();
        if (stream_state == 2 || stream_state == 3) return true;  // BUFFERING or PLAYING
        // Check radio player
        int radio_state = RadioPlayer_GetState();
        if (radio_state >= 1 && radio_state <= 3) return true;  // CONNECTING, BUFFERING, PLAYING
        return false;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool last_discharging = false;
        charging = power_manager_->IsCharging();
        discharging = power_manager_->IsDischarging();
        if (discharging != last_discharging) {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
        level = power_manager_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }

    virtual void OnDeviceIdle() override {
        // Restore Friend Connect display after AI interaction resets it to Standby
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        auto& svc = FriendService::GetInstance();
        if (!svc.IsEnabled()) return;
        auto display = GetDisplay();
        if (!display) return;
        if (svc.IsPairing()) {
            display->SetStatus("Đang tìm bạn...");
            display->SetEmotion("search");
        } else if (svc.IsPaired()) {
            if (svc.IsWalkieTalkieActive()) {
                display->SetStatus("📻đang gọi");
                display->SetEmotion("phone");
            } else if (svc.IsWalkieRxActive()) {
                std::string name = svc.GetFriendName();
                display->SetStatus(("📻" + name + " đang nói").c_str());
                display->SetEmotion("phone");
            } else if (walkie_mode_) {
                display->SetStatus("📻 Bộ đàm sẵn sàng");
                display->SetEmotion("phone");
            }
        } else if (walkie_mode_) {
            // Still in walkie mode but not yet paired (pairing in progress)
            display->SetEmotion("phone");
        }
#endif
    }

    virtual bool IsWalkieActive() override {
#if CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
        auto& svc = FriendService::GetInstance();
        return walkie_mode_ || svc.IsWalkieTalkieActive() || svc.IsWalkieRxActive();
#else
        return false;
#endif
    }
};

// C wrapper functions for Mp3Player (used by robot_control.c)
extern "C" {
    bool Mp3Player_Play(void* player, const char* path) {
        auto* mp3_player = static_cast<Mp3Player*>(player);
        return mp3_player->Play(std::string(path));
    }
    
    int Mp3Player_GetState(void* player) {
        auto* mp3_player = static_cast<Mp3Player*>(player);
        return static_cast<int>(mp3_player->GetState());
    }
    
    void Mp3Player_Stop(void* player) {
        auto* mp3_player = static_cast<Mp3Player*>(player);
        mp3_player->Stop();
    }
}

// ====== Album display control C interface for webserver ======

extern "C" {

void board_album_display_control(const char* action, int index, int interval_ms) {
    auto& board = static_cast<XINGZHI_CUBE_1_54TFT_WIFI&>(Board::GetInstance());
    if (strcmp(action, "start") == 0) {
        bool auto_adv = (interval_ms > 0);
        board.AlbumWebStart(index, auto_adv, interval_ms);
    } else if (strcmp(action, "stop") == 0) {
        board.AlbumWebStop();
    } else if (strcmp(action, "next") == 0) {
        board.AlbumWebNext();
    } else if (strcmp(action, "prev") == 0) {
        board.AlbumWebPrev();
    } else if (strcmp(action, "goto") == 0 && index >= 0) {
        board.AlbumWebGoto(index);
    }
}

int board_album_is_active(void) {
    auto& board = static_cast<XINGZHI_CUBE_1_54TFT_WIFI&>(Board::GetInstance());
    return board.AlbumWebIsActive();
}

int board_album_get_index(void) {
    auto& board = static_cast<XINGZHI_CUBE_1_54TFT_WIFI&>(Board::GetInstance());
    return board.AlbumWebGetIndex();
}

int board_album_get_count(void) {
    auto& board = static_cast<XINGZHI_CUBE_1_54TFT_WIFI&>(Board::GetInstance());
    return board.AlbumWebGetCount();
}

} // extern "C" album

// ====== Video Player C interface for webserver ======

extern "C" {

int VideoPlayer_PlayAvi(const char* path) {
    auto& board = static_cast<XINGZHI_CUBE_1_54TFT_WIFI&>(Board::GetInstance());
    return board.PlayVideoFromWeb(path);
}

void VideoPlayer_Stop(void) {
    auto& board = static_cast<XINGZHI_CUBE_1_54TFT_WIFI&>(Board::GetInstance());
    board.VideoWebStop();
}

} // extern "C" video

extern "C" {

void SdPlayer_Init(void) {
    // Called from board constructor after SD init
    // g_sd_player set by board code
}

int SdPlayer_Play(const char* filepath) {
    if (!g_sd_player) return 0;
    
    // Abort any ongoing TTS before playing music
    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();
    if (state == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    // Also stop streaming if active
    StreamPlayer_Stop();
    
    return g_sd_player->Play(std::string(filepath)) ? 1 : 0;
}

void SdPlayer_Stop(void) {
    if (g_sd_player) g_sd_player->Stop();
}

void SdPlayer_Pause(void) {
    if (g_sd_player) g_sd_player->Pause();
}

void SdPlayer_Resume(void) {
    if (g_sd_player) g_sd_player->Resume();
}

void SdPlayer_Next(void) {
    if (!g_sd_player) return;
    // Abort TTS
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    StreamPlayer_Stop();
    g_sd_player->Next();
}

void SdPlayer_Previous(void) {
    if (!g_sd_player) return;
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() == kDeviceStateSpeaking) {
        app.AbortSpeaking(kAbortReasonNone);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    StreamPlayer_Stop();
    g_sd_player->Previous();
}

int SdPlayer_GetState(void) {
    if (!g_sd_player) return 0;
    return static_cast<int>(g_sd_player->GetState());
}

const char* SdPlayer_GetCurrentTrack(void) {
    if (!g_sd_player) return "";
    static std::string s_track;
    s_track = g_sd_player->GetCurrentTrack();
    return s_track.c_str();
}

int SdPlayer_GetCurrentIndex(void) {
    if (!g_sd_player) return -1;
    return g_sd_player->GetCurrentIndex();
}

int SdPlayer_GetPlaylistSize(void) {
    if (!g_sd_player) return 0;
    return g_sd_player->GetPlaylistSize();
}

int SdPlayer_ListDir(const char* path, sd_file_entry_t* out_entries, int max_entries) {
    if (!g_sd_mounted || !out_entries || max_entries <= 0) return 0;
    
    DIR* dir = opendir(path);
    if (!dir) return 0;
    
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr && count < max_entries) {
        if (entry->d_name[0] == '.') continue;
        
        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
        
        struct stat st;
        if (stat(full_path, &st) != 0) continue;
        
        strncpy(out_entries[count].name, entry->d_name, sizeof(out_entries[count].name) - 1);
        out_entries[count].name[sizeof(out_entries[count].name) - 1] = '\0';
        strncpy(out_entries[count].path, full_path, sizeof(out_entries[count].path) - 1);
        out_entries[count].path[sizeof(out_entries[count].path) - 1] = '\0';
        out_entries[count].is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        out_entries[count].size = (long)st.st_size;
        count++;
    }
    closedir(dir);
    return count;
}

int SdPlayer_IsSdMounted(void) {
    return g_sd_mounted ? 1 : 0;
}

const char* SdPlayer_GetPlaylistEntry(int index) {
    if (!g_sd_player || index < 0 || index >= g_sd_player->GetPlaylistSize()) return NULL;
    if (!g_playlist_cache) return NULL;
    if (index >= (int)g_playlist_cache->size()) return NULL;
    return (*g_playlist_cache)[index].c_str();
}

int SdPlayer_ScanAndBuildPlaylist(const char* path) {
    if (!g_sd_player || !g_sd_mounted) return 0;
    int count = g_sd_player->ScanDirectory(std::string(path));
    return count;
}

int SdPlayer_IsAnyMusicPlaying(void) {
    // Check SD player
    if (g_sd_player && g_sd_player->GetState() != Mp3PlayerState::STOPPED) return 1;
    // Check stream player
    int stream_state = StreamPlayer_GetState();
    if (stream_state == 2 || stream_state == 3) return 1;  // BUFFERING or PLAYING
    // Check radio player
    int radio_state = RadioPlayer_GetState();
    if (radio_state >= 1 && radio_state <= 3) return 1;
    return 0;
}

void SdPlayer_SetRepeatMode(int mode) {
    if (g_sd_player) {
        g_sd_player->SetRepeatMode(static_cast<Mp3RepeatMode>(mode));
        ESP_LOGI(TAG, "SetRepeatMode: %d → actual: %d", mode, (int)g_sd_player->GetRepeatMode());
    } else {
        ESP_LOGW(TAG, "SetRepeatMode: g_sd_player is NULL!");
    }
}

int SdPlayer_GetRepeatMode(void) {
    if (g_sd_player) {
        return static_cast<int>(g_sd_player->GetRepeatMode());
    }
    return 0;
}

// ====== Chat AI Integration ======
#define MAX_CHAT_MESSAGES 20
#define MAX_MESSAGE_LENGTH 512

struct ChatMessage {
    char role[16];        // "user" or "assistant"
    char content[MAX_MESSAGE_LENGTH];
    int64_t timestamp;
};

static ChatMessage s_chat_history[MAX_CHAT_MESSAGES];
static int s_chat_count = 0;
static int s_chat_write_idx = 0;
static char s_last_ai_response[MAX_MESSAGE_LENGTH] = {0};
static char s_chat_history_json[8192] = {0};  // Large buffer for JSON array
static SemaphoreHandle_t s_chat_mutex = NULL;

static void init_chat_storage() {
    if (!s_chat_mutex) {
        s_chat_mutex = xSemaphoreCreateMutex();
    }
}

void add_chat_message(const char* role, const char* content) {
    init_chat_storage();
    if (xSemaphoreTake(s_chat_mutex, portMAX_DELAY)) {
        ChatMessage* msg = &s_chat_history[s_chat_write_idx];
        strncpy(msg->role, role, sizeof(msg->role) - 1);
        msg->role[sizeof(msg->role) - 1] = '\0';
        strncpy(msg->content, content, sizeof(msg->content) - 1);
        msg->content[sizeof(msg->content) - 1] = '\0';
        msg->timestamp = esp_timer_get_time() / 1000000;  // seconds
        
        s_chat_write_idx = (s_chat_write_idx + 1) % MAX_CHAT_MESSAGES;
        if (s_chat_count < MAX_CHAT_MESSAGES) {
            s_chat_count++;
        }
        
        xSemaphoreGive(s_chat_mutex);
        ESP_LOGI(TAG, "Chat message added: [%s] %s", role, content);
    }
}

void set_robot_emoji(const char* emotion) {
    if (!emotion || strlen(emotion) == 0) return;
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        auto& app = Application::GetInstance();
        std::string emo(emotion);
        app.Schedule([display, emo]() {
            display->SetEmotion(emo.c_str());
            ESP_LOGI(TAG, "Emoji set: %s", emo.c_str());
        });
    }
}

void send_text_to_ai(const char* text) {
    if (!text || strlen(text) == 0) {
        ESP_LOGW(TAG, "send_text_to_ai: empty text");
        return;
    }
    
    // Add user message to history
    add_chat_message("user", text);
    
    // Get display and show user message on robot screen
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& app = Application::GetInstance();
    
    // Play popup sound to acknowledge message received
    app.PlaySound(Lang::Sounds::OGG_POPUP);
    
    // Display user message on robot screen
    app.Schedule([display, user_msg = std::string(text)]() {
        display->SetChatMessage("user", user_msg.c_str());
        ESP_LOGI(TAG, "Displayed user message on robot: %s", user_msg.c_str());
    });
    
    // Try to send text to AI server using wake word trick
    // Server will treat text as STT result and process with LLM
    std::string text_str(text);
    if (app.SendChatText(text_str)) {
        ESP_LOGI(TAG, "Text sent to AI server via wake word trick, waiting for TTS response...");
        // Server response will be handled by OnIncomingJson callback in application.cc
        // which will update display with TTS text, play audio, and save to chat history
        return;
    }
    
    // Fall back to demo mode if server is not connected
    ESP_LOGW(TAG, "Server not connected, using demo mode response");
    
    // Generate demo response after 1.5 seconds
    app.Schedule([display, user_msg = std::string(text)]() {
        vTaskDelay(pdMS_TO_TICKS(1500));
        
        // Convert to lowercase for matching
        std::string lower_msg = user_msg;
        for (auto& c : lower_msg) {
            c = tolower(c);
        }
        
        // Generate demo response based on user input (with length limit)
        std::string ai_response;
        
        // Date/Time related
        if (lower_msg.find("ngày") != std::string::npos || lower_msg.find("date") != std::string::npos ||
            lower_msg.find("hôm nay") != std::string::npos || lower_msg.find("nay") != std::string::npos) {
            // Get current date
            time_t now;
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);
            char date_str[64];
            strftime(date_str, sizeof(date_str), "%d/%m/%Y", &timeinfo);
            ai_response = std::string("Hôm nay là ") + date_str;
        } else if (lower_msg.find("giờ") != std::string::npos || lower_msg.find("time") != std::string::npos ||
                   lower_msg.find("mấy giờ") != std::string::npos) {
            // Get current time
            time_t now;
            struct tm timeinfo;
            time(&now);
            localtime_r(&now, &timeinfo);
            char time_str[32];
            strftime(time_str, sizeof(time_str), "%H:%M:%S", &timeinfo);
            ai_response = std::string("Bây giờ là ") + time_str;
        }
        // Greetings
        else if (lower_msg.find("hi") != std::string::npos || lower_msg.find("hello") != std::string::npos || 
                 lower_msg.find("xin chào") != std::string::npos || lower_msg.find("chào") != std::string::npos) {
            ai_response = "Xin chào! Tôi có thể giúp gì?";
        } 
        // Name
        else if (lower_msg.find("name") != std::string::npos || lower_msg.find("tên") != std::string::npos) {
            ai_response = "Tôi là Xiaozhi Robot!";
        } 
        // Help
        else if (lower_msg.find("help") != std::string::npos || lower_msg.find("giúp") != std::string::npos) {
            ai_response = "Tôi có thể: trả lời ngày giờ, trò chuyện...";
        } 
        // Dance
        else if (lower_msg.find("dance") != std::string::npos || lower_msg.find("nhảy") != std::string::npos) {
            ai_response = "OK! Để tôi nhảy cho bạn xem!";
        }
        // Weather
        else if (lower_msg.find("thời tiết") != std::string::npos || lower_msg.find("weather") != std::string::npos) {
            ai_response = "Tính năng thời tiết cần server AI.";
        }
        // Default - Note: Demo mode, connect to AI server for full features
        else {
            // Keep response short to avoid buffer issues
            if (user_msg.length() > 30) {
                ai_response = "Demo: Kết nối server AI để trò chuyện!";
            } else {
                ai_response = "Demo: \"" + user_msg + "\" - Kết nối server để AI trả lời!";
            }
        }
        
        // Ensure response is not too long (max 100 chars for safety)
        if (ai_response.length() > 100) {
            ai_response = ai_response.substr(0, 97) + "...";
        }
        
        ESP_LOGI(TAG, "Demo AI response: %s", ai_response.c_str());
        
        // Play notification sound
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
        
        // Display AI response on robot screen
        display->SetChatMessage("assistant", ai_response.c_str());
        
        // Add to chat history
        add_chat_message("assistant", ai_response.c_str());
        
        // Update last response for web UI
        strncpy(s_last_ai_response, ai_response.c_str(), sizeof(s_last_ai_response) - 1);
        s_last_ai_response[sizeof(s_last_ai_response) - 1] = '\0';
        
        ESP_LOGI(TAG, "Demo AI response displayed successfully");
    });
}

const char* get_chat_history_json(void) {
    init_chat_storage();
    if (xSemaphoreTake(s_chat_mutex, pdMS_TO_TICKS(100))) {
        s_chat_history_json[0] = '\0';
        strcat(s_chat_history_json, "[");
        
        int start_idx = (s_chat_count < MAX_CHAT_MESSAGES) ? 0 : s_chat_write_idx;
        for (int i = 0; i < s_chat_count; i++) {
            int idx = (start_idx + i) % MAX_CHAT_MESSAGES;
            ChatMessage* msg = &s_chat_history[idx];
            
            if (i > 0) strcat(s_chat_history_json, ",");
            
            char entry[1536];
            // Escape quotes in content
            char escaped_content[MAX_MESSAGE_LENGTH * 2];
            const char* src = msg->content;
            char* dst = escaped_content;
            while (*src && (dst - escaped_content) < (int)sizeof(escaped_content) - 2) {
                if (*src == '"' || *src == '\\') {
                    *dst++ = '\\';
                }
                *dst++ = *src++;
            }
            *dst = '\0';
            
            snprintf(entry, sizeof(entry), "{\"role\":\"%s\",\"content\":\"%s\",\"timestamp\":%lld}",
                     msg->role, escaped_content, msg->timestamp);
            strcat(s_chat_history_json, entry);
        }
        strcat(s_chat_history_json, "]");
        
        xSemaphoreGive(s_chat_mutex);
    } else {
        strcpy(s_chat_history_json, "[]");
    }
    return s_chat_history_json;
}

const char* get_last_ai_response(void) {
    return s_last_ai_response;
}

// ====== Volume control C interface for IR remote ======
int Board_GetVolume(void) {
    if (!g_board_instance) return -1;
    auto codec = g_board_instance->GetAudioCodec();
    if (!codec) return -1;
    return codec->output_volume();
}

void Board_SetVolume(int volume) {
    if (!g_board_instance) return;
    auto codec = g_board_instance->GetAudioCodec();
    if (!codec) return;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    codec->SetOutputVolume(volume);
}

// ====== Mic Recorder C interface for webserver ======
static FILE* g_rec_file = nullptr;
static volatile bool g_rec_active = false;
static volatile uint32_t g_rec_samples = 0;
static SemaphoreHandle_t g_rec_mutex = nullptr;

static void mic_rec_init_mutex(void) {
    if (!g_rec_mutex) {
        g_rec_mutex = xSemaphoreCreateMutex();
    }
}

// Write WAV header (16-bit mono PCM)
static void wav_write_header(FILE* f, uint32_t sample_rate, uint32_t data_size) {
    uint32_t chunk_size = 36 + data_size;
    uint16_t audio_format = 1; // PCM
    uint16_t num_channels = 1;
    uint32_t byte_rate = sample_rate * num_channels * 2;
    uint16_t block_align = num_channels * 2;
    uint16_t bits_per_sample = 16;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f);
    fwrite(&chunk_size, 4, 1, f);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    uint32_t fmt_size = 16;
    fwrite(&fmt_size, 4, 1, f);
    fwrite(&audio_format, 2, 1, f);
    fwrite(&num_channels, 2, 1, f);
    fwrite(&sample_rate, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits_per_sample, 2, 1, f);
    fwrite("data", 1, 4, f);
    fwrite(&data_size, 4, 1, f);
}

int MicRecorder_Start(const char* filepath) {
    ESP_LOGI(TAG, "MicRecorder_Start: enter, filepath=%s", filepath ? filepath : "NULL");
    mic_rec_init_mutex();

    if (g_rec_active) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - already recording");
        return 0;
    }
    if (!g_board_instance) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - g_board_instance is NULL");
        return 0;
    }
    if (!g_sd_mounted) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - g_sd_mounted is false");
        return 0;
    }

    // Create Recordings directory if needed
    struct stat st;
    if (stat("/sdcard/Recordings", &st) != 0) {
        int mkret = mkdir("/sdcard/Recordings", 0775);
        ESP_LOGI(TAG, "MicRecorder_Start: mkdir /sdcard/Recordings ret=%d errno=%d", mkret, errno);
    }

    if (xSemaphoreTake(g_rec_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - mutex timeout");
        return 0;
    }

    ESP_LOGI(TAG, "MicRecorder_Start: opening file %s", filepath);
    g_rec_file = fopen(filepath, "wb");
    if (!g_rec_file) {
        xSemaphoreGive(g_rec_mutex);
        ESP_LOGE(TAG, "MicRecorder_Start: FAIL - cannot open %s, errno=%d", filepath, errno);
        return 0;
    }

    // Write placeholder WAV header (will update at stop)
    wav_write_header(g_rec_file, AUDIO_INPUT_SAMPLE_RATE, 0);
    g_rec_samples = 0;
    g_rec_active = true;

    auto codec = g_board_instance->GetAudioCodec();
    ESP_LOGI(TAG, "MicRecorder_Start: codec=%p", (void*)codec);
    if (codec) {
        codec->SetInputTap([](const int16_t* samples, int count) {
            if (!g_rec_active || !g_rec_file) return;
            fwrite(samples, sizeof(int16_t), count, g_rec_file);
            g_rec_samples += count;
        });
        ESP_LOGI(TAG, "MicRecorder_Start: SetInputTap OK");
    } else {
        ESP_LOGE(TAG, "MicRecorder_Start: WARNING - codec is NULL, no audio will be captured!");
    }

    xSemaphoreGive(g_rec_mutex);
    ESP_LOGI(TAG, "MicRecorder_Start: SUCCESS → %s", filepath);
    return 1;
}

int MicRecorder_Stop(void) {
    mic_rec_init_mutex();
    if (!g_rec_active) return 0;

    if (xSemaphoreTake(g_rec_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) return 0;

    g_rec_active = false;

    // Clear input tap
    if (g_board_instance) {
        auto codec = g_board_instance->GetAudioCodec();
        if (codec) {
            codec->ClearInputTap();
        }
    }

    if (g_rec_file) {
        // Update WAV header with actual data size
        uint32_t data_size = g_rec_samples * sizeof(int16_t);
        wav_write_header(g_rec_file, AUDIO_INPUT_SAMPLE_RATE, data_size);
        fflush(g_rec_file);
        fclose(g_rec_file);
        g_rec_file = nullptr;
    }

    uint32_t duration_ms = (g_rec_samples * 1000) / AUDIO_INPUT_SAMPLE_RATE;
    xSemaphoreGive(g_rec_mutex);
    ESP_LOGI(TAG, "MicRecorder: stopped, %lu samples (%.1fs)", (unsigned long)g_rec_samples, duration_ms / 1000.0f);
    return 1;
}

int MicRecorder_IsRecording(void) {
    return g_rec_active ? 1 : 0;
}

uint32_t MicRecorder_GetDurationMs(void) {
    if (g_rec_samples == 0) return 0;
    return (g_rec_samples * 1000) / AUDIO_INPUT_SAMPLE_RATE;
}

} // extern "C"

// ====== Show Image: Direct LCD Blit (no StreamTV, keeps MQTT/WS alive) ======
// POST query to miniZ → download JPEG → decode to RGB565 → blit to LCD panel.
// Conversation stays connected during 8s image display.

// Helper: Download content from URL into PSRAM buffer. Returns byte count.
static int ShowImage_DownloadHttp(const char* url, uint8_t** out_buf) {
    constexpr size_t kMaxSize = 256 * 1024;

    esp_http_client_config_t config = {};
    config.url = url;
    config.timeout_ms = 15000;
    config.buffer_size = 4096;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return 0;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(client); return 0; }

    int content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "ShowImage HTTP: status %d for %s", status, url);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return 0;
    }

    size_t capacity = (content_length > 0 && (size_t)content_length <= kMaxSize)
        ? (size_t)content_length : 4096;
    uint8_t* buf = (uint8_t*)heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM);
    if (!buf) { esp_http_client_close(client); esp_http_client_cleanup(client); return 0; }

    size_t total = 0;
    while (total < kMaxSize) {
        int space = (int)(capacity - total);
        if (space <= 0) {
            size_t new_cap = std::min(capacity * 2, kMaxSize);
            if (new_cap <= capacity) break;
            uint8_t* nb = (uint8_t*)heap_caps_realloc(buf, new_cap, MALLOC_CAP_SPIRAM);
            if (!nb) break;
            buf = nb;
            capacity = new_cap;
            space = (int)(capacity - total);
        }
        int r = esp_http_client_read(client, (char*)buf + total, space);
        if (r <= 0) break;
        total += (size_t)r;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total < 4) { heap_caps_free(buf); return 0; }
    *out_buf = buf;
    return (int)total;
}

// Helper: Decode JPEG buffer → 240x240 RGB565 (letterboxed, centered, black borders)
static bool ShowImage_DecodeJpeg(const uint8_t* jpeg_data, size_t jpeg_size,
                                  uint16_t* out_rgb565, int disp_w, int disp_h) {
    if (jpeg_size < 4 || jpeg_data[0] != 0xFF || jpeg_data[1] != 0xD8) {
        ESP_LOGW(TAG, "ShowImage: not JPEG (magic: %02X %02X)", jpeg_data[0], jpeg_data[1]);
        return false;
    }

    // Pass 1: parse header for dimensions
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.rotate = JPEG_ROTATE_0D;

    jpeg_dec_handle_t dec = nullptr;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) return false;

    jpeg_dec_io_t io = {};
    io.inbuf = (unsigned char*)jpeg_data;
    io.inbuf_len = (int)jpeg_size;

    jpeg_dec_header_info_t hdr = {};
    if (jpeg_dec_parse_header(dec, &io, &hdr) != JPEG_ERR_OK) {
        jpeg_dec_close(dec); return false;
    }
    int img_w = hdr.width, img_h = hdr.height;
    jpeg_dec_close(dec);

    ESP_LOGI(TAG, "ShowImage: JPEG %dx%d (%d bytes)", img_w, img_h, (int)jpeg_size);

    // Calculate scaled dimensions (fit display, multiples of 8 for decoder)
    int target_w = img_w, target_h = img_h;
    if (img_w > disp_w || img_h > disp_h) {
        float scale = std::min((float)disp_w / img_w, (float)disp_h / img_h);
        target_w = ((int)(img_w * scale) / 8) * 8;
        target_h = ((int)(img_h * scale) / 8) * 8;
        if (target_w < 8) target_w = 8;
        if (target_h < 8) target_h = 8;
    }

    // Pass 2: decode with scale
    jpeg_dec_config_t cfg2 = DEFAULT_JPEG_DEC_CONFIG();
    cfg2.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg2.rotate = JPEG_ROTATE_0D;
    if (target_w != img_w || target_h != img_h) {
        cfg2.scale.width = (uint16_t)target_w;
        cfg2.scale.height = (uint16_t)target_h;
    }

    if (jpeg_dec_open(&cfg2, &dec) != JPEG_ERR_OK) return false;

    io.inbuf = (unsigned char*)jpeg_data;
    io.inbuf_len = (int)jpeg_size;
    io.inbuf_remain = 0;
    hdr = {};
    if (jpeg_dec_parse_header(dec, &io, &hdr) != JPEG_ERR_OK) {
        jpeg_dec_close(dec); return false;
    }

    int outbuf_len = 0;
    if (jpeg_dec_get_outbuf_len(dec, &outbuf_len) != JPEG_ERR_OK || outbuf_len <= 0) {
        jpeg_dec_close(dec); return false;
    }

    uint8_t* decode_buf = (uint8_t*)jpeg_calloc_align(outbuf_len, 16);
    if (!decode_buf) { jpeg_dec_close(dec); return false; }

    io.outbuf = decode_buf;
    jpeg_error_t ret = jpeg_dec_process(dec, &io);
    jpeg_dec_close(dec);

    if (ret != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "ShowImage: JPEG decode failed: %d", ret);
        jpeg_free_align(decode_buf); return false;
    }

    // Letterbox into display buffer (centered, black borders)
    int draw_w = std::min(target_w, disp_w);
    int draw_h = std::min(target_h, disp_h);
    int x_off = (disp_w - draw_w) / 2;
    int y_off = (disp_h - draw_h) / 2;

    memset(out_rgb565, 0, (size_t)disp_w * disp_h * 2);
    uint16_t* src = (uint16_t*)decode_buf;
    for (int y = 0; y < draw_h; y++) {
        memcpy(out_rgb565 + (y_off + y) * disp_w + x_off,
               src + y * target_w, (size_t)draw_w * 2);
    }
    jpeg_free_align(decode_buf);

    ESP_LOGI(TAG, "ShowImage: decoded %dx%d → %dx%d", img_w, img_h, target_w, target_h);
    return true;
}

extern "C" {

// Show image: POST query to miniZ → download JPEG → decode → LCD blit → 8s → restore LVGL.
// Keeps MQTT/WS connected — conversation continues during display.
int Board_ShowImage(const char* server_url_c, const char* query, const char* image_url) {
    if (!g_board_instance) return 0;
    if ((!query || query[0] == '\0') && (!image_url || image_url[0] == '\0')) return 0;

    std::string server_url = (server_url_c && server_url_c[0])
        ? server_url_c : "http://192.168.0.216:8001";

    // Step 1: POST to miniZ /slideshow/show_image (server searches & prepares JPEG)
    std::string post_url = server_url + "/slideshow/show_image";
    ESP_LOGI(TAG, "ShowImage: POST query='%s' url='%s'", query ? query : "", image_url ? image_url : "");

    std::string json_body = "{";
    if (query && query[0]) {
        json_body += "\"query\":\"";
        for (const char* p = query; *p; p++) {
            if (*p == '"') json_body += "\\\"";
            else if (*p == '\\') json_body += "\\\\";
            else json_body += *p;
        }
        json_body += "\"";
    }
    if (image_url && image_url[0]) {
        if (json_body.length() > 1) json_body += ",";
        json_body += "\"image_url\":\"";
        for (const char* p = image_url; *p; p++) {
            if (*p == '"') json_body += "\\\"";
            else if (*p == '\\') json_body += "\\\\";
            else json_body += *p;
        }
        json_body += "\"";
    }
    json_body += "}";

    esp_http_client_config_t config = {};
    config.url = post_url.c_str();
    config.method = HTTP_METHOD_POST;
    config.timeout_ms = 20000;
    config.buffer_size = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return 0;
    esp_http_client_set_header(client, "Content-Type", "application/json");

    esp_err_t err = esp_http_client_open(client, json_body.length());
    if (err != ESP_OK) { esp_http_client_cleanup(client); return 0; }
    esp_http_client_write(client, json_body.c_str(), json_body.length());
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);

    // Read response — may contain "image_url" field
    char resp[512] = {};
    int total_read = 0;
    while (total_read < (int)sizeof(resp) - 1) {
        int r = esp_http_client_read(client, resp + total_read, sizeof(resp) - 1 - total_read);
        if (r <= 0) break;
        total_read += r;
    }
    resp[total_read] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    bool server_ok = (status == 200
        && !strstr(resp, "\"success\":false")
        && !strstr(resp, "\"success\": false"));
    ESP_LOGI(TAG, "ShowImage: POST status=%d ok=%d resp=%.200s", status, server_ok, resp);

    // Parse image_url from response JSON (if server returns it)
    std::string resp_url;
    if (server_ok) {
        const char* key = "\"image_url\":\"";
        const char* p = strstr(resp, key);
        if (p) {
            p += strlen(key);
            const char* end = strchr(p, '"');
            if (end) resp_url.assign(p, end - p);
        }
    }

    // Step 2: Download JPEG (try multiple sources)
    uint8_t* jpeg_data = nullptr;
    int jpeg_size = 0;

    // Try 1: miniZ /frame/3/0 — StreamTV Slideshow frame (240×240 JPEG, always available after POST)
    if (server_ok) {
        std::string get_url = server_url + "/frame/3/0";
        ESP_LOGI(TAG, "ShowImage: GET %s", get_url.c_str());
        jpeg_size = ShowImage_DownloadHttp(get_url.c_str(), &jpeg_data);
    }
    // Try 2: image_url from POST response
    if (jpeg_size == 0 && !resp_url.empty()) {
        ESP_LOGI(TAG, "ShowImage: GET response url: %s", resp_url.c_str());
        jpeg_size = ShowImage_DownloadHttp(resp_url.c_str(), &jpeg_data);
    }
    // Try 3: original image_url parameter
    if (jpeg_size == 0 && image_url && image_url[0]) {
        ESP_LOGI(TAG, "ShowImage: GET original url: %s", image_url);
        jpeg_size = ShowImage_DownloadHttp(image_url, &jpeg_data);
    }

    if (jpeg_size == 0 || !jpeg_data) {
        ESP_LOGE(TAG, "ShowImage: all download attempts failed");
        return 0;
    }
    ESP_LOGI(TAG, "ShowImage: downloaded %d bytes", jpeg_size);

    // Step 3: Decode JPEG → RGB565
    uint16_t* rgb565 = (uint16_t*)heap_caps_malloc(240 * 240 * 2, MALLOC_CAP_SPIRAM);
    if (!rgb565) { heap_caps_free(jpeg_data); return 0; }

    bool ok = ShowImage_DecodeJpeg(jpeg_data, (size_t)jpeg_size, rgb565, 240, 240);
    heap_caps_free(jpeg_data);

    if (!ok) { heap_caps_free(rgb565); return 0; }

    // Step 4: Hand RGB565 to LVGL via SetPreviewImage — no lvgl_port_stop, conversation stays alive
    // JPEG decoder outputs RGB565_BE (big-endian), use LV_COLOR_FORMAT_RGB565_SWAPPED
    auto* lcd = static_cast<LcdDisplay*>(Board::GetInstance().GetDisplay());
    auto img = std::make_unique<LvglAllocatedImage>(
        rgb565, (size_t)240 * 240 * 2, 240, 240, 240 * 2, LV_COLOR_FORMAT_RGB565);
    lcd->SetPreviewImage(std::move(img));
    // rgb565 now owned by LvglAllocatedImage — do NOT free here

    ESP_LOGI(TAG, "ShowImage: handed to LVGL preview, auto-dismisses in 5s");
    return 1;
}

// Direct image download + display. No miniZ query needed — just URL.
int Board_DirectShowImage(const char* image_url, int duration_ms) {
    if (!g_board_instance || !image_url || image_url[0] == '\0') return 0;

    ESP_LOGI(TAG, "DirectShowImage: %s (%dms)", image_url, duration_ms);

    uint8_t* jpeg_data = nullptr;
    int jpeg_size = ShowImage_DownloadHttp(image_url, &jpeg_data);
    if (jpeg_size == 0 || !jpeg_data) {
        ESP_LOGE(TAG, "DirectShowImage: download failed");
        return 0;
    }

    uint16_t* rgb565 = (uint16_t*)heap_caps_malloc(240 * 240 * 2, MALLOC_CAP_SPIRAM);
    if (!rgb565) { heap_caps_free(jpeg_data); return 0; }

    bool ok = ShowImage_DecodeJpeg(jpeg_data, (size_t)jpeg_size, rgb565, 240, 240);
    heap_caps_free(jpeg_data);
    if (!ok) { heap_caps_free(rgb565); return 0; }

    // Hand RGB565 to LVGL via SetPreviewImage — no lvgl_port_stop, conversation stays alive
    // JPEG decoder outputs RGB565_LE, use LV_COLOR_FORMAT_RGB565 (same as camera)
    auto* lcd = static_cast<LcdDisplay*>(Board::GetInstance().GetDisplay());
    auto img = std::make_unique<LvglAllocatedImage>(
        rgb565, (size_t)240 * 240 * 2, 240, 240, 240 * 2, LV_COLOR_FORMAT_RGB565);
    lcd->SetPreviewImage(std::move(img));
    // rgb565 now owned by LvglAllocatedImage — do NOT free here

    ESP_LOGI(TAG, "DirectShowImage: handed to LVGL preview, auto-dismisses in 5s");
    return 1;
}

} // extern "C"

// ====== Video Search & Play via miniZ MCP server (for LLM tool calls) ======
extern "C" {

// Search YouTube via miniZ MCP server. Returns 1 on success, 0 on failure.
// title_out receives the video title (if non-NULL). Does NOT auto-play.
int Board_VideoSearch(const char* query, char* title_out, int title_out_len) {
    if (!g_board_instance || !query || query[0] == '\0') return 0;

    // Read stream server URL from NVS (same as ShowStreamSelection)
    std::string server_url = "http://192.168.0.216:8001";
    {
        nvs_handle_t handle;
        if (nvs_open("stream", NVS_READONLY, &handle) == ESP_OK) {
            size_t len = 0;
            if (nvs_get_str(handle, "server_url", nullptr, &len) == ESP_OK && len > 0) {
                char* buf = (char*)malloc(len);
                if (buf && nvs_get_str(handle, "server_url", buf, &len) == ESP_OK) {
                    server_url = buf;
                }
                free(buf);
            }
            nvs_close(handle);
        }
    }

    // POST /external/search_and_play to miniZ MCP server
    std::string post_url = server_url + "/external/search_and_play";
    ESP_LOGI(TAG, "Video search: query='%s' url='%s'", query, post_url.c_str());

    // Build JSON body: {"query":"..."}
    std::string json_body = "{\"query\":\"";
    for (const char* p = query; *p; p++) {
        if (*p == '"') json_body += "\\\"";
        else if (*p == '\\') json_body += "\\\\";
        else json_body += *p;
    }
    json_body += "\"}";

    esp_http_client_config_t config = {};
    config.url = post_url.c_str();
    config.method = HTTP_METHOD_POST;
    config.timeout_ms = 15000;
    config.buffer_size = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Video search: HTTP client init failed");
        return 0;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");

    // Use streaming API: open → write → fetch_headers → read
    esp_err_t err = esp_http_client_open(client, json_body.length());
    bool success = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Video search: HTTP open failed: %d", err);
        esp_http_client_cleanup(client);
        return 0;
    }

    int wret = esp_http_client_write(client, json_body.c_str(), json_body.length());
    if (wret < 0) {
        ESP_LOGE(TAG, "Video search: HTTP write failed");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return 0;
    }

    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);

    // Handle chunked transfer (content_len == -1) by reading up to 1KB
    int read_size = (content_len > 0 && content_len < 1024) ? content_len : 1024;
    if (status == 200) {
        char* resp = (char*)malloc(read_size + 1);
        if (resp) {
            int total_read = 0;
            while (total_read < read_size) {
                int r = esp_http_client_read(client, resp + total_read, read_size - total_read);
                if (r <= 0) break;
                total_read += r;
            }
            resp[total_read] = '\0';

            if (strstr(resp, "\"success\":true") || strstr(resp, "\"success\": true")) {
                success = true;
                if (title_out && title_out_len > 0) {
                    const char* t = strstr(resp, "\"title\":\"");
                    if (t) {
                        t += 9;
                        const char* end = strchr(t, '"');
                        if (end) {
                            int tlen = end - t;
                            if (tlen >= title_out_len) tlen = title_out_len - 1;
                            memcpy(title_out, t, tlen);
                            title_out[tlen] = '\0';
                        }
                    }
                }
                ESP_LOGI(TAG, "Video search: found video");
            } else {
                ESP_LOGW(TAG, "Video search: server returned: %s", resp);
            }
            free(resp);
        }
    } else {
        ESP_LOGE(TAG, "Video search: HTTP status=%d content_len=%d", status, content_len);
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return success ? 1 : 0;
}

void Board_VideoStop(void) {
    if (!g_board_instance) return;
    g_board_instance->VideoStopStream();
}

int Board_VideoIsPlaying(void) {
    if (!g_board_instance) return 0;
    return g_board_instance->VideoIsPlaying() ? 1 : 0;
}

} // extern "C" video

DECLARE_BOARD(XINGZHI_CUBE_1_54TFT_WIFI);
