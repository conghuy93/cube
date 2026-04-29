#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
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

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <nvs_flash.h>
#include <atomic>
#include <cerrno>

#include <driver/i2c_master.h>
#include <driver/rtc_io.h>
#include <driver/sdmmc_host.h>
#include <esp_lcd_ili9341.h>
#include <esp_sleep.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#ifdef CONFIG_TOUCH_PANEL_ENABLE
#include <esp_lcd_touch.h>
#include <esp_lcd_touch_ft5x06.h>
#include "display/lcd_touch.h"
#endif

#include "mcp_server.h"
#include "mp3_player.h"
#include "mp3_player_c.h"
#include "stream_player.h"

// 16px Vietnamese font (generated from Arial, includes U+1EA0-U+1EF9 + fallback to montserrat_14 for LVGL symbols)
extern const lv_font_t font_vietnamese_16;
#include "radio_player.h"
#include "minitv_player.h"
#include "stream_minitv.h"
#include "pc_info_display.h"
#include <esp_jpeg_dec.h>
#include <esp_lcd_panel_ops.h>
#include "display/lvgl_display/jpg/jpeg_to_image.h"
#include "display/lvgl_display/gif/gifdec.h"

// Robot control
#include "robot_control.h"
#include "webserver.h"
#include "robot_mcp_controller.h"
#include "qrcode_display.h"
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

// Friend Connect removed
#include "display/lvgl_display/gif/lvgl_gif.h"

// Forward declaration for C function in robot_control.c
extern "C" void set_music_player_ptr(void* mp3_player_ptr);
extern "C" void set_system_audio_player_ptr(void* player_ptr);

#define TAG "XiaozhiAIIoTEs3n28p"
#define TOUCH_FT62XX_DEFAULT_THRESHOLD 64

// Forward declaration
class XiaozhiAIIoTEs3n28p;

// ====== Global pointers for C interface (must be before class methods) ======
static XiaozhiAIIoTEs3n28p* g_board_instance = nullptr;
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

class XiaozhiAIIoTEs3n28p : public WifiBoard {
private:
    Button boot_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    SpiLcdDisplay* display_;
    PowerSaveTimer* power_save_timer_;
    PowerManager* power_manager_;
    i2c_master_bus_handle_t codec_i2c_bus_ = nullptr;
#ifdef CONFIG_TOUCH_PANEL_ENABLE
    LcdTouch* touch_ = nullptr;
    SemaphoreHandle_t touch_isr_mux_ = nullptr;
#endif
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Mp3Player* mp3_player_ = nullptr;
    Mp3Player* system_audio_player_ = nullptr;  // Silent player for dance audio (no UI callbacks)
    bool music_mode_ = false;
    bool sd_card_mounted_ = false;
    httpd_handle_t robot_webserver_ = nullptr;
    bool robot_initialized_ = false;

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

    // SD music GIF player (replaces arc-ring visualizer)
    uint8_t* music_gif_data_         = nullptr;  // PSRAM buffer for raw GIF bytes
    lv_img_dsc_t music_gif_raw_dsc_  = {};       // img_dsc pointing to above buffer
    LvglGif* music_gif_player_       = nullptr;  // LVGL-timer-driven GIF animator
    lv_obj_t* music_gif_img_         = nullptr;  // lv_img widget inside music_panel_
    std::vector<std::string> music_gif_list_;    // Cached d1/d2/d3/d4/d5 paths on SD
    std::string music_last_sd_track_;            // Full path last seen — triggers GIF reload on change

    // Spectrum bars for music visualization
    static constexpr int SPECTRUM_BAR_COUNT = 12;
    lv_obj_t* spectrum_bars_[SPECTRUM_BAR_COUNT] = {nullptr};
    int spectrum_heights_[SPECTRUM_BAR_COUNT] = {0};
    uint32_t spectrum_seed_ = 12345;  // For pseudo-random animation

    // Auto LED music mode tracking
    bool music_led_active_ = false;        // True when we switched LEDs for music
    led_state_t led_saved_before_music_;    // LED state before music auto-switch

    // Persistent nav overlay: triangle (back) + circle (home) in top-right corner
    lv_obj_t* nav_back_btn_ = nullptr;   // ◄ = go back / return to previous task
    lv_obj_t* nav_home_btn_ = nullptr;   // ● = open main app menu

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

    // Media cycle (double-tap): 0=off→Music, 1=Music→off, 2=off→Radio, 3=Radio→off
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
    std::string stream_pending_channel_;  // MCP: auto-play this channel after channels load

    // PC Info display mode (native LVGL watch-face)
    bool pc_info_mode_ = false;
    PcInfoDisplay* pc_info_display_ = nullptr;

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
    volatile bool album_gif_playing_ = false;  // true while GIF frame loop is active
    volatile int  album_nav_delta_    = 0;     // +1=next, -1=prev, signaled to GIF loop
    int album_slide_interval_ms_ = 5000;     // 5 seconds per slide
    bool album_auto_advance_ = false;        // true = auto-advance (web-controlled)
    static constexpr int ALBUM_VISIBLE_ITEMS = 5;
    static constexpr int ALBUM_DISPLAY_W = DISPLAY_WIDTH;
    static constexpr int ALBUM_DISPLAY_H = DISPLAY_HEIGHT;
    static constexpr int ALBUM_DMA_ROWS = 4;

    // Volume button combo detection for entering radio mode
    bool volume_up_pressed_ = false;
    bool volume_down_pressed_ = false;
    bool volume_combo_triggered_ = false;  // Suppresses the 2nd release click after a combo

    // App Menu (long press touch / BOOT fallback)
    enum AppMenuItem {
        APP_MENU_AI = 0,       // Trợ lý AI
        APP_MENU_MUSIC,        // Nhạc SD
        APP_MENU_VIDEO,        // Video player
        APP_MENU_STREAM,       // Stream video
        APP_MENU_ALBUM,        // Album ảnh SD Card
        APP_MENU_RADIO,        // Radio online
        APP_MENU_CLOCK,        // Đồng hồ
        APP_MENU_PCINFO,       // PC Info monitor
        APP_MENU_QR,           // QR code điều khiển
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
        
        // Get actual audio energy (0.0 - 1.0)
        float energy = ninja_led_get_audio_energy();
        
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

    // ===== Persistent Nav Overlay (top-right corner) =====
    // Two small semi-transparent buttons always on top:
    //   ◄ (back triangle, left)  — quay lại tác vụ trước
    //   ● (home circle, right)   — mở menu chính
    // Touch areas (constants used in HandleTouchTap hit-test):
    static constexpr int NAV_BTN_SIZE  = 30;
    static constexpr int NAV_BTN_Y_MAX = 36;   // tap_y must be < this to hit nav area
    // Back:  tap_x in [DISPLAY_WIDTH-64, DISPLAY_WIDTH-34]
    // Home:  tap_x in [DISPLAY_WIDTH-32, DISPLAY_WIDTH-1]

    void CreateNavButtons() {
        if (nav_back_btn_) return;
        lvgl_port_lock(0);
        auto screen = lv_screen_active();

        // ── Back button (triangle ◄) ─────────────────────────────────────────
        nav_back_btn_ = lv_obj_create(screen);
        lv_obj_set_size(nav_back_btn_, NAV_BTN_SIZE, NAV_BTN_SIZE);
        lv_obj_set_pos(nav_back_btn_, DISPLAY_WIDTH - 64, 3);
        lv_obj_set_style_bg_color(nav_back_btn_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(nav_back_btn_, LV_OPA_40, 0);
        lv_obj_set_style_border_width(nav_back_btn_, 1, 0);
        lv_obj_set_style_border_color(nav_back_btn_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_border_opa(nav_back_btn_, LV_OPA_30, 0);
        lv_obj_set_style_radius(nav_back_btn_, 6, 0);
        lv_obj_clear_flag(nav_back_btn_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(nav_back_btn_, LV_OBJ_FLAG_HIDDEN);
        {
            lv_obj_t* lbl = lv_label_create(nav_back_btn_);
            lv_label_set_text(lbl, LV_SYMBOL_LEFT);
            lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
            lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        }

        // ── Home button (circle ●) ───────────────────────────────────────────
        nav_home_btn_ = lv_obj_create(screen);
        lv_obj_set_size(nav_home_btn_, NAV_BTN_SIZE, NAV_BTN_SIZE);
        lv_obj_set_pos(nav_home_btn_, DISPLAY_WIDTH - 32, 3);
        lv_obj_set_style_bg_color(nav_home_btn_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(nav_home_btn_, LV_OPA_40, 0);
        lv_obj_set_style_border_width(nav_home_btn_, 1, 0);
        lv_obj_set_style_border_color(nav_home_btn_, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_border_opa(nav_home_btn_, LV_OPA_30, 0);
        lv_obj_set_style_radius(nav_home_btn_, NAV_BTN_SIZE / 2, 0);  // fully rounded = circle
        lv_obj_clear_flag(nav_home_btn_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(nav_home_btn_, LV_OBJ_FLAG_HIDDEN);
        {
            lv_obj_t* lbl = lv_label_create(nav_home_btn_);
            lv_label_set_text(lbl, LV_SYMBOL_HOME);
            lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
            lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        }

        lvgl_port_unlock();
    }

    // Show or hide nav buttons; bring to front so they always overlay other panels.
    void UpdateNavButtons() {
        if (!nav_back_btn_ || !nav_home_btn_) return;
        // Show when any app/mode is active AND the app menu itself is not open.
        bool show = !app_menu_visible_ && (
            music_mode_ || radio_mode_ || minitv_mode_ || stream_mode_ ||
            clock_display_visible_ || pc_info_mode_ ||
            playlist_selection_mode_ || video_selection_mode_ ||
            radio_selection_mode_ || stream_selection_mode_ ||
            album_selection_mode_ || album_slideshow_mode_);
        lvgl_port_lock(0);
        if (show) {
            lv_obj_remove_flag(nav_back_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(nav_home_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(nav_back_btn_);
            lv_obj_move_foreground(nav_home_btn_);
        } else {
            lv_obj_add_flag(nav_back_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(nav_home_btn_, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
    }

    // ===== App Menu (long press touch / BOOT fallback) =====
    void CreateAppMenu() {
        if (app_menu_panel_) return;
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // Full-screen black panel
        app_menu_panel_ = lv_obj_create(screen);
        lv_obj_set_size(app_menu_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_align(app_menu_panel_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(app_menu_panel_, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(app_menu_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(app_menu_panel_, 0, 0);
        lv_obj_set_style_radius(app_menu_panel_, 0, 0);
        lv_obj_set_style_pad_all(app_menu_panel_, 0, 0);
        lv_obj_clear_flag(app_menu_panel_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);

        // ── 5 cols × 2 rows grid layout ─────────────────────────────────────
        // Screen 320×240: each cell = 64×120 px
        // Icon bg (52×52) + 5px gap + label (16px) = 73px → top margin = (120-73)/2 = 23
        static constexpr int COLS      = 5;
        static constexpr int CELL_W    = DISPLAY_WIDTH  / COLS;   // 64
        static constexpr int CELL_H    = DISPLAY_HEIGHT / 2;      // 120
        static constexpr int BG_SIZE   = 52;
        static constexpr int BG_TOP    = 23;
        static constexpr int LABEL_TOP = BG_TOP + BG_SIZE + 5;    // 80

        // Subtle cell dividers
        for (int c = 1; c < COLS; c++) {
            lv_obj_t* vl = lv_obj_create(app_menu_panel_);
            lv_obj_set_size(vl, 1, DISPLAY_HEIGHT);
            lv_obj_set_pos(vl, c * CELL_W - 1, 0);
            lv_obj_set_style_bg_color(vl, lv_color_hex(0x1e1e30), 0);
            lv_obj_set_style_bg_opa(vl, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(vl, 0, 0);
            lv_obj_clear_flag(vl, LV_OBJ_FLAG_SCROLLABLE);
        }
        {
            lv_obj_t* hl = lv_obj_create(app_menu_panel_);
            lv_obj_set_size(hl, DISPLAY_WIDTH, 1);
            lv_obj_set_pos(hl, 0, CELL_H - 1);
            lv_obj_set_style_bg_color(hl, lv_color_hex(0x1e1e30), 0);
            lv_obj_set_style_bg_opa(hl, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(hl, 0, 0);
            lv_obj_clear_flag(hl, LV_OBJ_FLAG_SCROLLABLE);
        }

        static const char* icons_sym[] = {
            LV_SYMBOL_EYE_OPEN, LV_SYMBOL_AUDIO,  LV_SYMBOL_VIDEO,
            LV_SYMBOL_PLAY,     LV_SYMBOL_IMAGE,  LV_SYMBOL_WIFI,
            LV_SYMBOL_BELL,     LV_SYMBOL_CHARGE, LV_SYMBOL_SETTINGS,
        };
        static const char* app_labels[] = {
            "AI",
            "Nh\xe1\xba\xa1""c",          // Nhạc
            "Video",
            "Stream",
            "Album",
            "Radio",
            "Gi\xe1\xbb\x9d",             // Giờ
            "PC",
            "QR",
        };
        static const uint32_t bg_colors[] = {
            0xe74c3c, 0x3498db, 0x9b59b6, 0x1abc9c, 0x27ae60,
            0xe67e22, 0x17a2b8, 0x5d8aa8, 0xf39c12,
        };

        for (int i = 0; i < APP_MENU_COUNT; i++) {
            int col = i % COLS;
            int row = i / COLS;
            int bx  = col * CELL_W + (CELL_W - BG_SIZE) / 2;  // centered in col
            int by  = row * CELL_H + BG_TOP;

            // Colored rounded-square icon background
            app_menu_bgs_[i] = lv_obj_create(app_menu_panel_);
            lv_obj_set_size(app_menu_bgs_[i], BG_SIZE, BG_SIZE);
            lv_obj_set_pos(app_menu_bgs_[i], bx, by);
            lv_obj_set_style_bg_color(app_menu_bgs_[i], lv_color_hex(bg_colors[i]), 0);
            lv_obj_set_style_bg_opa(app_menu_bgs_[i], LV_OPA_COVER, 0);
            lv_obj_set_style_radius(app_menu_bgs_[i], 14, 0);
            lv_obj_set_style_border_width(app_menu_bgs_[i], 0, 0);
            lv_obj_set_style_pad_all(app_menu_bgs_[i], 0, 0);
            lv_obj_clear_flag(app_menu_bgs_[i], LV_OBJ_FLAG_SCROLLABLE);

            // Symbol centered in bg
            app_menu_icons_[i] = lv_label_create(app_menu_bgs_[i]);
            lv_obj_set_style_text_font(app_menu_icons_[i], &lv_font_montserrat_20, 0);
            lv_obj_set_style_text_color(app_menu_icons_[i], lv_color_hex(0xffffff), 0);
            lv_label_set_text(app_menu_icons_[i], icons_sym[i]);
            lv_obj_align(app_menu_icons_[i], LV_ALIGN_CENTER, 0, 0);

            // App name label below bg
            app_menu_labels_[i] = lv_label_create(app_menu_panel_);
            lv_obj_set_style_text_font(app_menu_labels_[i], &font_vietnamese_16, 0);
            lv_obj_set_style_text_color(app_menu_labels_[i], lv_color_hex(0xe0e0e0), 0);
            lv_label_set_text(app_menu_labels_[i], app_labels[i]);
            lv_obj_set_width(app_menu_labels_[i], CELL_W - 2);
            lv_obj_set_style_text_align(app_menu_labels_[i], LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(app_menu_labels_[i], col * CELL_W + 1, row * CELL_H + LABEL_TOP);
        }

        // Auto-hide timer (8 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
        for (int i = 0; i < APP_MENU_COUNT; i++) {
            if (i == app_menu_selected_) {
                // White border = keyboard-nav cursor on top of icon
                lv_obj_set_style_border_width(app_menu_bgs_[i], 3, 0);
                lv_obj_set_style_border_color(app_menu_bgs_[i], lv_color_hex(0xffffff), 0);
                lv_obj_set_style_border_opa(app_menu_bgs_[i], LV_OPA_COVER, 0);
            } else {
                lv_obj_set_style_border_width(app_menu_bgs_[i], 0, 0);
            }
        }
        lvgl_port_unlock();
        esp_timer_stop(app_menu_timer_);
        esp_timer_start_once(app_menu_timer_, 8000000);
    }
    
    void ShowAppMenu() {
        if (app_menu_visible_) return;
        
        if (!app_menu_panel_) CreateAppMenu();
        if (!app_menu_panel_) return;
        
        app_menu_visible_ = true;
        app_menu_selected_ = 0;
        
        UpdateAppMenuSelection();
        
        lvgl_port_lock(0);
        lv_obj_remove_flag(app_menu_panel_, LV_OBJ_FLAG_HIDDEN);
        // Hide other panels
        if (music_panel_) lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
        if (clock_panel_) lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        clock_display_visible_ = false;
        
        esp_timer_start_once(app_menu_timer_, 8000000);
        UpdateNavButtons();  // hide nav overlay while app menu is open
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
        UpdateNavButtons();  // re-evaluate nav overlay visibility after menu closes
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
        }
    }

    // ===== Playlist Selection UI =====
    void CreatePlaylistSelection() {
        if (playlist_panel_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // Full-screen panel for playlist selection
        playlist_panel_ = lv_obj_create(screen);
        lv_obj_set_size(playlist_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
        UpdateNavButtons();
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
        UpdateNavButtons();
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
                 lower.compare(lower.size()-5, 5, ".jpeg") == 0 ||
                 lower.compare(lower.size()-4, 4, ".gif") == 0)) {
                album_image_list_.push_back(std::string(base) + "/" + name);
            }
        }
        closedir(d);
        // Sort by name for consistent order
        std::sort(album_image_list_.begin(), album_image_list_.end());
    }

    static bool IsGifPath(const std::string& path) {
        return path.size() > 4 &&
               tolower((unsigned char)path[path.size()-4]) == '.' &&
               tolower((unsigned char)path[path.size()-3]) == 'g' &&
               tolower((unsigned char)path[path.size()-2]) == 'i' &&
               tolower((unsigned char)path[path.size()-1]) == 'f';
    }

    // Play a GIF in a frame loop. Returns when album_stop_requested_ or album_nav_delta_ != 0.
    void PlayGifToPanel(const std::string& path) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) { ESP_LOGW("Album", "Cannot open GIF: %s", path.c_str()); return; }
        fseek(f, 0, SEEK_END);
        size_t file_size = (size_t)ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t magic[3];
        if (fread(magic, 1, 3, f) != 3 || memcmp(magic, "GIF", 3) != 0) {
            fclose(f); return;
        }
        fseek(f, 0, SEEK_SET);

        uint8_t* gif_data = (uint8_t*)heap_caps_malloc(file_size, MALLOC_CAP_SPIRAM);
        if (!gif_data) {
            ESP_LOGW("Album", "No PSRAM for GIF (%u bytes)", (unsigned)file_size);
            fclose(f); return;
        }
        if (fread(gif_data, 1, file_size, f) != file_size) {
            fclose(f); heap_caps_free(gif_data); return;
        }
        fclose(f);

        gd_GIF* gif = gd_open_gif_data(gif_data);
        if (!gif) { heap_caps_free(gif_data); return; }

        int gif_w = gif->width;
        int gif_h = gif->height;
        int draw_w = (gif_w < ALBUM_DISPLAY_W) ? gif_w : ALBUM_DISPLAY_W;
        int draw_h = (gif_h < ALBUM_DISPLAY_H) ? gif_h : ALBUM_DISPLAY_H;
        int x_off  = (ALBUM_DISPLAY_W - draw_w) / 2;
        int y_off  = (ALBUM_DISPLAY_H - draw_h) / 2;
        ESP_LOGI("Album", "GIF %s: %dx%d", path.c_str(), gif_w, gif_h);

        // Larger strip buffer: 20 rows = 25.6KB DRAM → only 12 DMA transactions per frame
        // instead of 60 (4 rows). Fewer SPI setup calls = much smoother playback.
        const int STRIP_ROWS = 20;
        uint16_t* strip_buf = (uint16_t*)heap_caps_malloc(
            (size_t)ALBUM_DISPLAY_W * STRIP_ROWS * 2,
            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        bool strip_owned = (strip_buf != nullptr);
        if (!strip_buf) {
            strip_buf = album_dma_buf_;  // fallback to existing 4-row buffer
        }
        int strip_rows = strip_owned ? STRIP_ROWS : ALBUM_DMA_ROWS;

        while (!album_stop_requested_ && album_nav_delta_ == 0) {
            int64_t frame_start = esp_timer_get_time() / 1000;  // measure from frame START

            int ret = gd_get_frame(gif);
            if (ret == 0) { gd_rewind(gif); continue; }  // loop animation
            if (ret < 0) break;

            gd_render_frame(gif, gif->canvas);  // BGRA8888 into gif->canvas (PSRAM)

            // Convert PSRAM canvas → DRAM strip → Panel directly (skip intermediate PSRAM buffer)
            const uint8_t* src = gif->canvas;
            for (int y = 0; y < ALBUM_DISPLAY_H && !album_stop_requested_; y += strip_rows) {
                int h = strip_rows;
                if (y + h > ALBUM_DISPLAY_H) h = ALBUM_DISPLAY_H - y;

                for (int row = 0; row < h; row++) {
                    int gy = y + row;
                    uint16_t* dst_row = strip_buf + row * ALBUM_DISPLAY_W;
                    int src_y = gy - y_off;

                    if (src_y < 0 || src_y >= draw_h) {
                        memset(dst_row, 0, ALBUM_DISPLAY_W * 2);
                        continue;
                    }
                    if (x_off > 0) memset(dst_row, 0, x_off * 2);

                    // Per-pixel BGRA→RGB565 BE; no alpha branch — canvas already composited
                    const uint8_t* sp = src + (size_t)src_y * gif_w * 4;
                    uint16_t* dp = dst_row + x_off;
                    for (int x = 0; x < draw_w; x++, sp += 4) {
                        *dp++ = __builtin_bswap16(
                            ((uint16_t)(sp[2] & 0xF8) << 8) |
                            ((uint16_t)(sp[1] & 0xFC) << 3) |
                            (sp[0] >> 3));
                    }
                    if (x_off + draw_w < ALBUM_DISPLAY_W)
                        memset(dst_row + x_off + draw_w, 0,
                               (ALBUM_DISPLAY_W - x_off - draw_w) * 2);
                }
                esp_lcd_panel_draw_bitmap(panel_, 0, y, ALBUM_DISPLAY_W, y + h, strip_buf);
            }

            // Wait remainder of frame delay measured from frame start
            int delay_ms = gif->gce.delay * 10;
            if (delay_ms < 20) delay_ms = 100;
            int64_t deadline = frame_start + delay_ms;
            while (!album_stop_requested_ && album_nav_delta_ == 0 &&
                   (esp_timer_get_time() / 1000) < deadline) {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }

        if (strip_owned) heap_caps_free(strip_buf);
        gd_close_gif(gif);
        heap_caps_free(gif_data);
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
        lv_obj_set_size(album_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
        lv_label_set_text(hint, "Cham = ph\xc3\xa1t  |  gi\xe1\xbb\xaf = tho\xc3\xa1t");
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -4);

        esp_timer_create_args_t ta = {};
        ta.callback = [](void* arg) {
            static_cast<XiaozhiAIIoTEs3n28p*>(arg)->HideAlbumSelection();
        };
        ta.arg = this;
        ta.name = "album_sel_timeout";
        esp_timer_create(&ta, &album_selection_timeout_timer_);

        lvgl_port_unlock();
    }

    void ShowAlbumSelection() {
        ScanAlbumImages();
        if (album_image_list_.empty()) {
            GetDisplay()->ShowNotification("Khong co anh (JPG/GIF)");
            return;
        }
        if (!album_panel_) CreateAlbumSelection();
        if (!album_panel_) return;

        album_selection_mode_ = true;
        UpdateNavButtons();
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
        UpdateNavButtons();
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
        if (album_gif_playing_) { album_nav_delta_ = 1; return; }  // signal GIF loop to advance
        int total = (int)album_image_list_.size();
        for (int attempt = 0; attempt < total; attempt++) {
            album_slideshow_index_ = (album_slideshow_index_ + 1) % total;
            if (IsGifPath(album_image_list_[album_slideshow_index_])) continue;  // skip GIFs in direct-nav
            if (DecodeJpegToBuffer(album_image_list_[album_slideshow_index_], album_decoded_buf_)) {
                DrawAlbumBufferToPanel();
                return;
            }
            ESP_LOGW("Album", "AlbumNext skip: %s", album_image_list_[album_slideshow_index_].c_str());
        }
    }

    void AlbumPrevImage() {
        if (!album_slideshow_mode_ || album_image_list_.empty()) return;
        if (album_gif_playing_) { album_nav_delta_ = -1; return; }  // signal GIF loop to go back
        int total = (int)album_image_list_.size();
        for (int attempt = 0; attempt < total; attempt++) {
            album_slideshow_index_ = (album_slideshow_index_ - 1 + total) % total;
            if (IsGifPath(album_image_list_[album_slideshow_index_])) continue;  // skip GIFs in direct-nav
            if (DecodeJpegToBuffer(album_image_list_[album_slideshow_index_], album_decoded_buf_)) {
                DrawAlbumBufferToPanel();
                return;
            }
            ESP_LOGW("Album", "AlbumPrev skip: %s", album_image_list_[album_slideshow_index_].c_str());
        }
    }

    void AlbumGotoImage(int idx) {
        if (!album_slideshow_mode_ || album_image_list_.empty()) return;
        if (album_gif_playing_) { album_nav_delta_ = 0; album_stop_requested_ = true; return; }
        int total = (int)album_image_list_.size();
        album_slideshow_index_ = ((idx % total) + total) % total;
        if (IsGifPath(album_image_list_[album_slideshow_index_])) return;
        if (DecodeJpegToBuffer(album_image_list_[album_slideshow_index_], album_decoded_buf_)) {
            DrawAlbumBufferToPanel();
        }
    }

    // Slideshow task — LVGL is stopped during slideshow, so direct panel writes are safe
    static void AlbumSlideshowTaskFn(void* arg) {
        auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);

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

        int total = (int)self->album_image_list_.size();

        // If initial image is JPEG, pre-decode and draw it now
        if (!self->album_stop_requested_) {
            int idx = self->album_slideshow_index_;
            if (!IsGifPath(self->album_image_list_[idx])) {
                for (int attempt = 0; attempt < total && !self->album_stop_requested_; attempt++) {
                    idx = self->album_slideshow_index_;
                    if (IsGifPath(self->album_image_list_[idx])) break;  // let main loop handle GIF
                    if (self->DecodeJpegToBuffer(self->album_image_list_[idx], self->album_decoded_buf_)) {
                        self->DrawAlbumBufferToPanel();
                        break;
                    }
                    ESP_LOGW("Album", "Skip initial: %s", self->album_image_list_[idx].c_str());
                    self->album_slideshow_index_ = (idx + 1) % total;
                }
            }
        }

        int64_t last_advance = esp_timer_get_time() / 1000;

        while (!self->album_stop_requested_) {
            const std::string& cur_path = self->album_image_list_[self->album_slideshow_index_];

            if (IsGifPath(cur_path)) {
                // GIF: play frame loop until stopped or navigation requested
                self->album_gif_playing_ = true;
                self->PlayGifToPanel(cur_path);
                self->album_gif_playing_ = false;
                if (self->album_stop_requested_) break;
                // Apply navigation delta
                if (self->album_nav_delta_ != 0) {
                    self->album_slideshow_index_ = (self->album_slideshow_index_ + self->album_nav_delta_ + total) % total;
                    self->album_nav_delta_ = 0;
                }
                last_advance = esp_timer_get_time() / 1000;
            } else {
                // JPEG: wait for auto-advance or stop
                last_advance = esp_timer_get_time() / 1000;
                while (!self->album_stop_requested_) {
                    if (self->album_auto_advance_) {
                        int64_t now_ms = esp_timer_get_time() / 1000;
                        if ((now_ms - last_advance) >= self->album_slide_interval_ms_) {
                            last_advance = now_ms;
                            // Advance to next image (skip bad JPEGs, stop at GIF)
                            for (int attempt = 0; attempt < total && !self->album_stop_requested_; attempt++) {
                                int next = (self->album_slideshow_index_ + 1) % total;
                                self->album_slideshow_index_ = next;
                                if (IsGifPath(self->album_image_list_[next])) break;  // outer loop handles GIF
                                if (self->DecodeJpegToBuffer(self->album_image_list_[next], self->album_decoded_buf_)) {
                                    self->DrawAlbumBufferToPanel();
                                    break;
                                }
                                ESP_LOGW("Album", "Skip auto: %s", self->album_image_list_[next].c_str());
                            }
                            break;  // re-evaluate current path in outer loop
                        }
                    }
                    vTaskDelay(pdMS_TO_TICKS(200));
                }
            }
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
        album_gif_playing_ = false;
        album_nav_delta_ = 0;
        album_slideshow_mode_ = true;
        UpdateNavButtons();  // must call before lvgl_port_stop()

        // Stop LVGL timer task entirely — prevents LVGL from calling flush_cb
        // and overwriting our direct panel writes during slideshow
        lvgl_port_stop();

        xTaskCreate(AlbumSlideshowTaskFn, "album_slide", 8192, this, 5, &album_task_handle_);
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
        UpdateNavButtons();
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
                    auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
            lv_label_set_text(hint, "Cham = x\xc3\xa1" "c nh\xe1\xba\xadn  |  Vuot xuong = h\xe1\xbb\xa7y");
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
        lv_obj_set_size(radio_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | Cham = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        
        // Auto-hide timer (15 seconds)
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
        UpdateNavButtons();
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
        UpdateNavButtons();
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
        lv_obj_set_size(video_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | Cham = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
            self->HideVideoSelection();
        };
        timer_args.arg = this;
        timer_args.name = "video_sel_timeout";
        esp_timer_create(&timer_args, &video_selection_timer_);
        
        lvgl_port_unlock();
    }

    void ShowVideoSelection() {
        // Always hide music panel immediately to prevent it persisting when
        // HideAppMenu() restored it before StopAllApps() cleared music_mode_.
        if (music_panel_) {
            lvgl_port_lock(0);
            lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
        }
        // Ensure player exists and has scanned
        if (!minitv_player_) {
            minitv_player_ = new MiniTvPlayer(panel_, GetAudioCodec(), DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
        UpdateNavButtons();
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
        UpdateNavButtons();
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
            StreamPlayer_Stop();

            minitv_mode_ = true;
            UpdateNavButtons();
            auto& app = Application::GetInstance();
            app.GetAudioService().EnableWakeWordDetection(false);
            app.GetAudioService().SuspendPowerManagement();
            power_save_timer_->SetEnabled(false);

            // Auto LED: switch to music-reactive for video
            if (!music_led_active_) {
                led_state_t* led = get_led_state();
                led_saved_before_music_ = *led;
                music_led_active_ = true;
                ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
            }

            ESP_LOGI(TAG, "Video: isolated mode (wake_word=OFF, power_mgmt=OFF, MQTT=alive)");
        }
        
        minitv_player_->PlayAt(index);
        ESP_LOGI(TAG, "Video playing: %s", minitv_player_->GetVideoName(index).c_str());
    }

    struct RadioStartParams {
        XiaozhiAIIoTEs3n28p* self;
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
            self->UpdateNavButtons();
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
                self->UpdateNavButtons();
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
        UpdateNavButtons();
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
        UpdateNavButtons();

        // minitv_player_->Stop() blocks (vTaskDelay) waiting for tasks to finish.
        // Button callbacks run on esp_timer task — must NOT block.
        // Defer the stop to a short-lived task.
        if (minitv_player_) {
            struct StopCtx {
                MiniTvPlayer* player;
                XiaozhiAIIoTEs3n28p* self;
            };
            auto* ctx = new StopCtx{minitv_player_, this};
            xTaskCreateWithCaps([](void* arg) {
                auto* c = static_cast<StopCtx*>(arg);
                c->player->Stop();
                // Delete the player object to free SRAM (mutex, playlist, internal state).
                // It will be recreated fresh next time ShowVideoSelection() is called.
                delete c->player;
                c->self->minitv_player_ = nullptr;

                // Restore LED state
                if (c->self->music_led_active_) {
                    led_state_t* led = get_led_state();
                    *led = c->self->led_saved_before_music_;
                    ninja_led_update();
                    c->self->music_led_active_ = false;
                }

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
            // Restore LED state
            if (music_led_active_) {
                led_state_t* led = get_led_state();
                *led = led_saved_before_music_;
                ninja_led_update();
                music_led_active_ = false;
            }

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
                XiaozhiAIIoTEs3n28p* self;
            };
            auto* ctx = new StopCtx{stream_minitv_, this};
            // Keep stream_mode_ = true while VideoTask still holds lvgl_port_lock().
            // Button handlers that check stream_mode_ will keep suppressing LVGL calls
            // (e.g. ShowVolumePopup) until the lock is actually released by VideoTask.
            xTaskCreateWithCaps([](void* arg) {
                auto* c = static_cast<StopCtx*>(arg);
                c->player->Stop();  // blocks until VideoTask releases LVGL lock
                // Delete the stream player to free SRAM (recreated in ShowStreamSelection).
                delete c->player;
                c->self->stream_minitv_ = nullptr;

                // NOW safe to clear stream_mode_ — LVGL is unlocked
                c->self->stream_mode_ = false;
                c->self->UpdateNavButtons();

                if (c->self->music_led_active_) {
                    led_state_t* led = get_led_state();
                    *led = c->self->led_saved_before_music_;
                    ninja_led_update();
                    c->self->music_led_active_ = false;
                }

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
            UpdateNavButtons();
            // Free the stream player object (recreated in ShowStreamSelection)
            if (stream_minitv_) {
                delete stream_minitv_;
                stream_minitv_ = nullptr;
            }
            if (music_led_active_) {
                led_state_t* led = get_led_state();
                *led = led_saved_before_music_;
                ninja_led_update();
                music_led_active_ = false;
            }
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
        lv_obj_set_size(stream_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
        lv_label_set_text(hint, LV_SYMBOL_UP " " LV_SYMBOL_DOWN " ch\xe1\xbb\x8dn | Cham = ph\xc3\xa1t");
        lv_obj_set_style_text_color(hint, lv_color_hex(0x556688), 0);
        lv_obj_set_style_text_font(hint, &font_vietnamese_16, 0);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);

        // Auto-hide timer
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = [](void* arg) {
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
        struct FetchCtx { XiaozhiAIIoTEs3n28p* self; std::string server_url; };
        auto* ctx = new FetchCtx{this, server_url};
        xTaskCreateWithCaps([](void* arg) {
            auto* c = static_cast<FetchCtx*>(arg);
            auto* self = c->self;
            std::string url = std::move(c->server_url);
            delete c;

            // Init StreamMiniTv if needed (for FetchChannels)
            if (!self->stream_minitv_) {
                self->stream_minitv_ = new StreamMiniTv(self->panel_, self->GetAudioCodec(), DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
                self->stream_pending_channel_.clear();
                self->PlayStreamChannel(0);
                vTaskDeleteWithCaps(nullptr);
                return;
            }

            // If a specific channel was pre-requested (MCP auto-play), match and play it
            if (!self->stream_pending_channel_.empty()) {
                std::string pending = std::move(self->stream_pending_channel_);
                self->stream_pending_channel_.clear();
                int auto_idx = -1;
                // Try numeric match
                bool is_num = !pending.empty();
                for (char ch : pending) if (!isdigit((unsigned char)ch)) { is_num = false; break; }
                if (is_num) {
                    int n = atoi(pending.c_str());
                    if (n >= 1 && n <= (int)self->stream_channel_names_.size()) auto_idx = n - 1;
                }
                if (auto_idx < 0) {
                    for (int i = 0; i < (int)self->stream_channel_names_.size(); i++) {
                        const std::string& name = self->stream_channel_names_[i];
                        if (name.size() >= pending.size()) {
                            for (size_t s = 0; s <= name.size() - pending.size(); s++) {
                                bool m = true;
                                for (size_t k = 0; k < pending.size(); k++)
                                    if (tolower((unsigned char)name[s+k]) != tolower((unsigned char)pending[k])) { m = false; break; }
                                if (m) { auto_idx = i; break; }
                            }
                        }
                        if (auto_idx >= 0) break;
                    }
                }
                if (auto_idx >= 0) {
                    self->PlayStreamChannel(auto_idx);
                    vTaskDeleteWithCaps(nullptr);
                    return;
                }
                // No match — fall through to show selection UI
            }

            // Multiple channels → show selection UI
            if (!self->stream_panel_) {
                self->CreateStreamSelectionPanel();
            }

            self->stream_selection_mode_ = true;
            self->UpdateNavButtons();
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
        UpdateNavButtons();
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
        UpdateNavButtons();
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

        // Auto LED: music-reactive
        if (!music_led_active_) {
            led_state_t* led = get_led_state();
            led_saved_before_music_ = *led;
            music_led_active_ = true;
            ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
        }

        ESP_LOGI(TAG, "Stream: playing channel %d", channel_index);
        stream_minitv_->Play(channel_index);
    }

    void ToggleLed() {
        led_state_t* led = get_led_state();
        if (led->mode == LED_MODE_OFF || led->brightness == 0) {
            // Turn ON: restore last mode/brightness or use defaults
            if (led->mode == LED_MODE_OFF) led->mode = LED_MODE_SOLID;
            if (led->brightness == 0) led->brightness = 50;
            ninja_led_set_mode(led->mode);
            ninja_led_set_brightness(led->brightness);
            GetDisplay()->ShowNotification("LED ON");
            ESP_LOGI(TAG, "LED toggled ON (mode=%d, brightness=%d)", led->mode, led->brightness);
        } else {
            // Turn OFF
            ninja_led_off();
            GetDisplay()->ShowNotification("LED OFF");
            ESP_LOGI(TAG, "LED toggled OFF");
        }
        save_led_state_to_nvs();
    }

    void CreateMusicDisplay() {
        if (music_panel_) return;  // Already created
        
        lvgl_port_lock(0);
        auto screen = lv_screen_active();
        
        // ===== Full-screen overlay with gradient background =====
        music_panel_ = lv_obj_create(screen);
        lv_obj_set_size(music_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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

        // ===== GIF background widget (must be FIRST child so labels render on top) =====
        music_gif_img_ = lv_image_create(music_panel_);
        lv_obj_set_size(music_gif_img_, DISPLAY_WIDTH, DISPLAY_HEIGHT - 30);  // 7/8 of screen
        lv_obj_align(music_gif_img_, LV_ALIGN_TOP_MID, 0, 0);
        lv_image_set_inner_align(music_gif_img_, LV_IMAGE_ALIGN_CENTER);
        lv_obj_set_style_bg_opa(music_gif_img_, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(music_gif_img_, LV_OBJ_FLAG_HIDDEN);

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
        lv_obj_set_size(music_progress_bar_, 200, 2);
        lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, 90);
        lv_bar_set_range(music_progress_bar_, 0, 100);
        lv_bar_set_value(music_progress_bar_, 0, LV_ANIM_OFF);
        // Track background — transparent so only the neon indicator shows
        lv_obj_set_style_bg_opa(music_progress_bar_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_radius(music_progress_bar_, 1, 0);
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
        lv_obj_align(sd_time_left_, LV_ALIGN_TOP_LEFT, 6, DISPLAY_HEIGHT - 26);
        lv_obj_set_style_text_color(sd_time_left_, lv_color_hex(0x99aabb), 0);
        lv_obj_set_style_text_font(sd_time_left_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
        
        sd_time_right_ = lv_label_create(music_panel_);
        lv_label_set_text(sd_time_right_, "");
        lv_obj_align(sd_time_right_, LV_ALIGN_TOP_RIGHT, -6, DISPLAY_HEIGHT - 26);
        lv_obj_set_style_text_color(sd_time_right_, lv_color_hex(0x99aabb), 0);
        lv_obj_set_style_text_font(sd_time_right_, &lv_font_montserrat_14, 0);
        lv_obj_add_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
        
        // SD control icons row — compact strip at the very bottom
        sd_ctrl_row_ = lv_obj_create(music_panel_);
        lv_obj_set_size(sd_ctrl_row_, 200, 14);
        lv_obj_align(sd_ctrl_row_, LV_ALIGN_TOP_MID, 0, DISPLAY_HEIGHT - 14);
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
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
            bool sd_track_changed = false;
            lvgl_port_lock(0);
            
            // Title
            std::string track = mp3_player_->GetCurrentTrack();
            size_t pos = track.find_last_of("/");
            std::string name = (pos != std::string::npos) ? track.substr(pos + 1) : track;
            // Remove .mp3 extension
            size_t ext = name.find_last_of(".");
            if (ext != std::string::npos) name = name.substr(0, ext);
            // Detect track change → will trigger GIF reload after unlock
            if (track != music_last_sd_track_) {
                music_last_sd_track_ = track;
                sd_track_changed = true;
            }
            const lv_font_t* sd_title_font = GetTextFont();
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
            
            // Hide SD arc rings and album inner (replaced by GIF)
            for (int i = 0; i < SD_ARC_RING_COUNT; i++) {
                if (sd_arc_rings_[i]) lv_obj_add_flag(sd_arc_rings_[i], LV_OBJ_FLAG_HIDDEN);
            }
            if (sd_album_inner_) lv_obj_add_flag(sd_album_inner_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_left_) lv_obj_clear_flag(sd_time_left_, LV_OBJ_FLAG_HIDDEN);
            if (sd_time_right_) lv_obj_clear_flag(sd_time_right_, LV_OBJ_FLAG_HIDDEN);
            if (sd_ctrl_row_) lv_obj_clear_flag(sd_ctrl_row_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(music_progress_bar_, LV_OBJ_FLAG_HIDDEN);
            
            // Song title — overlay at top of screen (above GIF)
            lv_obj_align(music_title_label_, LV_ALIGN_TOP_MID, 0, 4);
            lv_obj_set_width(music_title_label_, DISPLAY_WIDTH - 20);
            lv_obj_move_foreground(music_title_label_);
            // Artist always hidden in SD mode (no room in compact bar)
            lv_obj_add_flag(music_artist_label_, LV_OBJ_FLAG_HIDDEN);

            // ===== Progress bar — full-width top of bottom strip =====
            lv_obj_set_size(music_progress_bar_, DISPLAY_WIDTH - 16, 2);
            lv_obj_align(music_progress_bar_, LV_ALIGN_TOP_MID, 0, DISPLAY_HEIGHT - 30);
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
            // Track changed → reload GIF immediately in a background task
            if (sd_track_changed && music_mode_ && music_gif_img_) {
                xTaskCreateWithCaps([](void* arg) {
                    static_cast<XiaozhiAIIoTEs3n28p*>(arg)->StartMusicGif();
                    vTaskDeleteWithCaps(nullptr);
                }, "gif_chg", 4096, this, 3, nullptr, MALLOC_CAP_SPIRAM);
            }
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
            lv_obj_set_size(music_progress_bar_, 200, 2);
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
                lv_obj_set_size(music_progress_bar_, 200, 2);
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
                    lv_label_set_text(music_next_lyric_label_, "2x cham = Tho\xc3\xa1t");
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
        
        // ====== Auto LED music mode & Power save ======
        if (any_playing && !music_led_active_) {
            // Save current LED state before switching
            led_state_t* led = get_led_state();
            led_saved_before_music_ = *led;
            music_led_active_ = true;
            
            if (g_music_power_save.load()) {
                // Power save: turn off LED, dim display
                ninja_led_off();
                GetBacklight()->SetBrightness(1);
                g_music_power_save_applied.store(true);
                ESP_LOGI(TAG, "Music power save: LED off, display dimmed");
            } else {
                // Auto switch to MUSIC_REACTIVE mode
                ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
                ESP_LOGI(TAG, "Auto LED: switched to MUSIC_REACTIVE");
            }
        } else if (any_playing && music_led_active_) {
            // Check if power save mode toggled while playing
            bool ps = g_music_power_save.load();
            bool ps_applied = g_music_power_save_applied.load();
            if (ps && !ps_applied) {
                // Just enabled power save -> turn off LED, dim display
                ninja_led_off();
                GetBacklight()->SetBrightness(1);
                g_music_power_save_applied.store(true);
            } else if (!ps && ps_applied) {
                // Just disabled power save -> switch to MUSIC_REACTIVE
                ninja_led_set_mode(LED_MODE_MUSIC_REACTIVE);
                GetBacklight()->RestoreBrightness();
                g_music_power_save_applied.store(false);
            }
        } else if (!any_playing && music_led_active_) {
            // Music stopped -> restore previous LED state
            led_state_t* led = get_led_state();
            *led = led_saved_before_music_;
            ninja_led_update();
            music_led_active_ = false;
            if (g_music_power_save_applied.load()) {
                GetBacklight()->RestoreBrightness();
                g_music_power_save_applied.store(false);
            }
            ESP_LOGI(TAG, "Auto LED: restored previous state");
        }
    }

    static void MusicDisplayTimerCallback(void* arg) {
        auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
        lv_obj_set_size(clock_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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
        UpdateNavButtons();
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
        auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
            pc_info_display_ = new PcInfoDisplay(DISPLAY_WIDTH, DISPLAY_HEIGHT);
            pc_info_display_->Create();
        }
        pc_info_display_->SetServerUrl(server_url);
        pc_info_display_->Show(true);
        pc_info_display_->Start();
        pc_info_mode_ = true;
        UpdateNavButtons();
        ESP_LOGI(TAG, "PC Info mode started (server: %s)", server_url.c_str());
    }

    void StopPcInfoMode() {
        if (!pc_info_mode_) return;
        if (pc_info_display_) {
            pc_info_display_->Stop();
            pc_info_display_->Show(false);
        }
        pc_info_mode_ = false;
        UpdateNavButtons();
        ESP_LOGI(TAG, "PC Info mode stopped");
    }

    void InitializePowerManager() {
        power_manager_ = new PowerManager(CHARGING_DETECTION_GPIO);
        power_manager_->OnChargingStatusChanged([this](bool is_charging) {
            power_save_timer_->SetEnabled(!is_charging);
        });
    }

    void InitializePowerSaveTimer() {
        int sleep_sec = 60;
        int shutdown_sec = 300;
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
        g_pst_ptr = power_save_timer_;
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(1);
            robot_prepare_sleep();
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
            robot_wake_up();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(TAG, "Shutting down");
            robot_prepare_sleep();
            if (panel_) {
                esp_lcd_panel_disp_on_off(panel_, false);
            }
            esp_deep_sleep_start();
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = AUDIO_CODEC_I2C_NUM,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = DISPLAY_MIS0_PIN;
        buscfg.sclk_io_num = DISPLAY_SCK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

#ifdef CONFIG_TOUCH_PANEL_ENABLE
    static void IRAM_ATTR TouchIsrCallback(void* arg) {
        auto* board = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
        board->NotifyTouchEvent();
    }

    bool WaitForTouchEvent(TickType_t timeout = portMAX_DELAY) {
        if (touch_isr_mux_ == nullptr) {
            return false;
        }
        return xSemaphoreTake(touch_isr_mux_, timeout) == pdTRUE;
    }

    void NotifyTouchEvent() {
        if (touch_isr_mux_ == nullptr) {
            return;
        }
        BaseType_t x_higher_priority_task_woken = pdFALSE;
        xSemaphoreGiveFromISR(touch_isr_mux_, &x_higher_priority_task_woken);
        portYIELD_FROM_ISR(x_higher_priority_task_woken);
    }

    void HandleTouchTap(int16_t tap_x = 0, int16_t tap_y = 0) {
        power_save_timer_->WakeUp();

        // ── Nav buttons (top-right corner) ──────────────────────────────────
        // Intercept before any mode-specific handler so they work in every state.
        // Back (◄): x in [WIDTH-64, WIDTH-34], Home (●): x in [WIDTH-32, WIDTH-1]
        // Only active when app menu itself is not open.
        if (!app_menu_visible_ && tap_y < NAV_BTN_Y_MAX) {
            if (tap_x >= DISPLAY_WIDTH - 64 && tap_x < DISPLAY_WIDTH - 32) {
                // Back button: step back from current context (same logic as long-press)
                HandleTouchLongPress();
                return;
            }
            if (tap_x >= DISPLAY_WIDTH - 32) {
                // Home button: open app menu
                ShowAppMenu();
                return;
            }
        }

        if (app_menu_visible_) {
            ESP_LOGI(TAG, "AppMenu tap: x=%d y=%d (screen %dx%d)", tap_x, tap_y, DISPLAY_WIDTH, DISPLAY_HEIGHT);
            // Hit-test each icon individually — only trigger if tap lands within
            // the icon bg + label area (not just anywhere in the cell).
            static constexpr int AMCW   = DISPLAY_WIDTH  / 5;  // 64
            static constexpr int AMCH   = DISPLAY_HEIGHT / 2;  // 120
            static constexpr int AMBGSZ = 52;
            static constexpr int AMBGT  = 23;
            static constexpr int AMPAD  = 8;  // tap padding around icon
            int hit_idx = -1;
            for (int i = 0; i < APP_MENU_COUNT; i++) {
                int c = i % 5, r = i / 5;
                int bx = c * AMCW + (AMCW - AMBGSZ) / 2;
                int by = r * AMCH + AMBGT;
                if (tap_x >= bx - AMPAD && tap_x < bx + AMBGSZ + AMPAD &&
                    tap_y >= by - AMPAD && tap_y < by + AMBGSZ + 24 + AMPAD) {
                    hit_idx = i; break;
                }
            }
            if (hit_idx >= 0) {
                app_menu_selected_ = hit_idx;
                AppMenuSelect();
            } else {
                HideAppMenu();
            }
            return;
        }
        if (clock_display_visible_) {
            ShowClockDisplay(false);
            return;
        }
        if (pc_info_mode_) {
            StopPcInfoMode();
            return;
        }
        if (delete_confirm_mode_) {
            ExecuteDeleteConfirm();
            return;
        }
        if (radio_selection_mode_) {
            // Radio panel: items at y = 36 + i*40 — allow tapping directly on an item
            int item_i = (tap_y - 36) / 40;
            if (item_i >= 0 && item_i < RADIO_VISIBLE_ITEMS) {
                int count = RadioPlayer_GetStationCount();
                int start = radio_selected_index_ - RADIO_VISIBLE_ITEMS / 2;
                if (start < 0) start = 0;
                if (start + RADIO_VISIBLE_ITEMS > count) start = std::max(0, count - RADIO_VISIBLE_ITEMS);
                int new_idx = start + item_i;
                if (new_idx >= 0 && new_idx < count) radio_selected_index_ = new_idx;
            }
            RadioSelectionConfirm();
            return;
        }
        if (playlist_selection_mode_) {
            // Playlist panel: items at y = 40 + i*38
            // First tap → highlight (select); second tap on same item → play.
            int item_i = (tap_y - 40) / 38;
            if (item_i >= 0 && item_i < PLAYLIST_VISIBLE_ITEMS && mp3_player_) {
                int count = mp3_player_->GetPlaylistSize();
                int start = playlist_selected_index_ - PLAYLIST_VISIBLE_ITEMS / 2;
                if (start < 0) start = 0;
                if (start + PLAYLIST_VISIBLE_ITEMS > count) start = std::max(0, count - PLAYLIST_VISIBLE_ITEMS);
                int new_idx = start + item_i;
                if (new_idx >= 0 && new_idx < count) {
                    if (new_idx == playlist_selected_index_) {
                        // Already highlighted — confirm play
                        PlaylistSelectCurrent();
                    } else {
                        // New item — just highlight it
                        playlist_selected_index_ = new_idx;
                        UpdatePlaylistSelection();
                    }
                }
            }
            return;
        }
        if (video_selection_mode_) {
            // Video panel: items at y = 36 + i*40 — allow tapping directly on an item
            int item_i = (tap_y - 36) / 40;
            if (item_i >= 0 && item_i < VIDEO_VISIBLE_ITEMS && minitv_player_) {
                int count = minitv_player_->GetPlaylistSize();
                int start = video_selected_index_ - VIDEO_VISIBLE_ITEMS / 2;
                if (start < 0) start = 0;
                if (start + VIDEO_VISIBLE_ITEMS > count) start = std::max(0, count - VIDEO_VISIBLE_ITEMS);
                int new_idx = start + item_i;
                if (new_idx >= 0 && new_idx < count) video_selected_index_ = new_idx;
            }
            VideoSelectionConfirm();
            return;
        }
        if (stream_selection_mode_) {
            // Stream panel: items at y = 36 + i*40 — allow tapping directly on an item
            int item_i = (tap_y - 36) / 40;
            if (item_i >= 0 && item_i < STREAM_VISIBLE_ITEMS) {
                int count = (int)stream_channel_names_.size();
                int start = stream_selected_index_ - STREAM_VISIBLE_ITEMS / 2;
                if (start < 0) start = 0;
                if (start + STREAM_VISIBLE_ITEMS > count) start = std::max(0, count - STREAM_VISIBLE_ITEMS);
                int new_idx = start + item_i;
                if (new_idx >= 0 && new_idx < count) stream_selected_index_ = new_idx;
            }
            StreamSelectionConfirm();
            return;
        }
        if (album_selection_mode_) {
            // Album panel: items at y = 40 + i*38 — allow tapping directly on an item
            int item_i = (tap_y - 40) / 38;
            if (item_i >= 0 && item_i < ALBUM_VISIBLE_ITEMS) {
                int count = (int)album_image_list_.size();
                int start = album_selected_index_ - ALBUM_VISIBLE_ITEMS / 2;
                if (start < 0) start = 0;
                if (start + ALBUM_VISIBLE_ITEMS > count) start = std::max(0, count - ALBUM_VISIBLE_ITEMS);
                int new_idx = start + item_i;
                if (new_idx >= 0 && new_idx < count) album_selected_index_ = new_idx;
            }
            AlbumSelectCurrent();
            return;
        }
        if (album_slideshow_mode_) {
            StopAlbumSlideshow();
            ShowAlbumSelection();
            return;
        }
        if (radio_mode_) {
            ShowRadioSelection();
            return;
        }
        if (minitv_mode_ && minitv_player_) {
            if (minitv_player_->GetState() == MiniTvState::PLAYING) {
                minitv_player_->Pause();
            } else if (minitv_player_->GetState() == MiniTvState::PAUSED) {
                minitv_player_->Resume();
            }
            return;
        }
        if (stream_mode_) {
            StopStreamMode();
            return;
        }
        int stream_state = StreamPlayer_GetState();
        if (stream_state == 2 || stream_state == 3) {
            StreamPlayer_Stop();
            GetDisplay()->ShowNotification("Da tat nhac");
            Application::GetInstance().SetDeviceState(kDeviceStateIdle);
            return;
        }
        if (music_mode_ && mp3_player_) {
            if (mp3_player_->GetState() == Mp3PlayerState::PLAYING) {
                mp3_player_->Pause();
                GetDisplay()->ShowNotification("Paused");
            } else if (mp3_player_->GetState() == Mp3PlayerState::PAUSED) {
                mp3_player_->Resume();
                GetDisplay()->ShowNotification("Playing");
            }
            return;
        }
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateStarting) {
            EnterWifiConfigMode();
            return;
        }
        app.ToggleChatState();
    }

    void HandleTouchLongPress() {
        power_save_timer_->WakeUp();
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
            // Long press = delete the currently highlighted song
            if (mp3_player_ && playlist_selected_index_ >= 0 &&
                playlist_selected_index_ < mp3_player_->GetPlaylistSize()) {
                ShowDeleteConfirm(false, playlist_selected_index_);
            } else {
                HidePlaylistSelection();
            }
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
        if (minitv_mode_) {
            StopVideoMode();
            return;
        }
        if (stream_mode_) {
            StopStreamMode();
            return;
        }
        ShowAppMenu();
    }

    void HandleTouchDoubleTap() {
        power_save_timer_->WakeUp();
        if (app_menu_visible_) HideAppMenu();
        if (video_selection_mode_) HideVideoSelection();
        if (radio_selection_mode_) HideRadioSelection();
        if (playlist_selection_mode_) HidePlaylistSelection();
        if (stream_selection_mode_) HideStreamSelection();
        if (album_selection_mode_) HideAlbumSelection();
        if (album_slideshow_mode_) StopAlbumSlideshow();
        if (radio_mode_) {
            StopRadio();
            media_cycle_step_ = 0;
        }
        if (minitv_mode_) {
            StopVideoMode();
            media_cycle_step_ = 0;
        }
        if (stream_mode_) StopStreamMode();
        if (music_mode_) {
            StopMusicMode();
            media_cycle_step_ = 0;
        }
    }

    void HandleTouchSwipeUp() {
        power_save_timer_->WakeUp();
        if (app_menu_visible_) {
            AppMenuMoveRight();
            return;
        }
        if (radio_selection_mode_) {
            RadioSelectionMoveUp();
            return;
        }
        if (video_selection_mode_) {
            VideoSelectionMoveDown();
            return;
        }
        if (stream_selection_mode_) {
            StreamSelectionMoveDown();
            return;
        }
        if (playlist_selection_mode_) {
            PlaylistMoveDown();
            return;
        }
        if (album_selection_mode_) {
            AlbumMoveDown();
            return;
        }
        if (album_slideshow_mode_) {
            AlbumNextImage();
            return;
        }
        auto codec = GetAudioCodec();
        int volume = codec->output_volume() + 10;
        if (volume > 100) volume = 100;
        codec->SetOutputVolume(volume);
        if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
    }

    void HandleTouchSwipeDown() {
        power_save_timer_->WakeUp();
        if (app_menu_visible_) {
            AppMenuMoveLeft();
            return;
        }
        if (delete_confirm_mode_) {
            HideDeleteConfirm();
            return;
        }
        if (radio_selection_mode_) {
            RadioSelectionMoveDown();
            return;
        }
        if (video_selection_mode_) {
            VideoSelectionMoveUp();
            return;
        }
        if (stream_selection_mode_) {
            StreamSelectionMoveUp();
            return;
        }
        if (playlist_selection_mode_) {
            PlaylistMoveUp();
            return;
        }
        if (album_selection_mode_) {
            AlbumMoveUp();
            return;
        }
        if (album_slideshow_mode_) {
            AlbumPrevImage();
            return;
        }
        auto codec = GetAudioCodec();
        int volume = codec->output_volume() - 10;
        if (volume < 0) volume = 0;
        codec->SetOutputVolume(volume);
        if (!minitv_mode_ && !stream_mode_) ShowVolumePopup(volume);
    }

    void HandleTouchSwipeRight() {
        power_save_timer_->WakeUp();
        if (pc_info_mode_ && pc_info_display_) {
            pc_info_display_->CycleTheme();
            return;
        }
        if (music_mode_ && mp3_player_) {
            mp3_player_->Next();
            return;
        }
        if (radio_mode_) {
            RadioPlayer_Next();
            const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
            GetDisplay()->ShowNotification(std::string(">> ") + name);
            return;
        }
        auto backlight = GetBacklight();
        int brightness = backlight->brightness() + 5;
        if (brightness > 100) brightness = 100;
        backlight->SetBrightness(brightness);
        GetDisplay()->ShowNotification("Brightness: " + std::to_string(brightness));
    }

    void HandleTouchSwipeLeft() {
        power_save_timer_->WakeUp();
        if (pc_info_mode_ && pc_info_display_) {
            pc_info_display_->CycleTheme();
            return;
        }
        if (music_mode_ && mp3_player_) {
            mp3_player_->Previous();
            return;
        }
        if (radio_mode_) {
            RadioPlayer_Previous();
            const char* name = RadioPlayer_GetStationName(RadioPlayer_GetCurrentStation());
            GetDisplay()->ShowNotification(std::string("<< ") + name);
            return;
        }
        auto backlight = GetBacklight();
        int brightness = backlight->brightness() - 5;
        if (brightness < 0) brightness = 0;
        backlight->SetBrightness(brightness);
        GetDisplay()->ShowNotification("Brightness: " + std::to_string(brightness));
    }

    void InitializeTouch() {
        touch_isr_mux_ = xSemaphoreCreateBinary();
        if (TOUCH_RST_PIN != GPIO_NUM_NC) {
            const gpio_config_t rst_gpio_config = {
                .pin_bit_mask = BIT64(TOUCH_RST_PIN),
                .mode = GPIO_MODE_OUTPUT,
                .pull_up_en = GPIO_PULLUP_DISABLE,
                .pull_down_en = GPIO_PULLDOWN_DISABLE,
                .intr_type = GPIO_INTR_DISABLE,
            };
            gpio_config(&rst_gpio_config);
            gpio_set_level(TOUCH_RST_PIN, 0);
            vTaskDelay(pdMS_TO_TICKS(10));
            gpio_set_level(TOUCH_RST_PIN, 1);
            vTaskDelay(pdMS_TO_TICKS(200));
        }

        if (TOUCH_INT_PIN != GPIO_NUM_NC) {
            const gpio_config_t int_gpio_config = {
                .pin_bit_mask = BIT64(TOUCH_INT_PIN),
                .mode = GPIO_MODE_INPUT,
                .pull_up_en = GPIO_PULLUP_ENABLE,
                .pull_down_en = GPIO_PULLDOWN_DISABLE,
                .intr_type = GPIO_INTR_NEGEDGE,
            };
            gpio_config(&int_gpio_config);
            gpio_install_isr_service(0);
            gpio_intr_enable(TOUCH_INT_PIN);
            gpio_isr_handler_add(TOUCH_INT_PIN, TouchIsrCallback, this);
        }

        const esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH - 1,
            .y_max = DISPLAY_HEIGHT - 1,
            .rst_gpio_num = GPIO_NUM_NC,
            .int_gpio_num = GPIO_NUM_NC,
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy  = DISPLAY_SWAP_XY ? 1U : 0U,
                // Mirrors are applied manually in RunTouchTask AFTER the driver
                // has already done swap_xy. Setting them here (before swap) would
                // use the wrong axis range and produce out-of-bounds coordinates.
                .mirror_x = 0U,
                .mirror_y = 0U,
            },
        };

        esp_lcd_panel_io_handle_t tp_io_handle = nullptr;
        esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
        tp_io_config.dev_addr = TOUCH_I2C_ADDR;
        tp_io_config.scl_speed_hz = 400 * 1000;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_config, &tp_io_handle));

        esp_lcd_touch_handle_t tp_handle = nullptr;
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, &tp_handle));

        uint8_t threshold_reg[1] = {TOUCH_FT62XX_DEFAULT_THRESHOLD};
        esp_lcd_panel_io_tx_param(tp_io_handle, 0x80, threshold_reg, 1);

        // At 270° rotation, after the driver's swap_xy both touch axes are
        // physically inverted relative to the display coordinate space:
        //   portrait_y → display_x  (left of landscape = y≈319 → needs mirror)
        //   portrait_x → display_y  (top  of landscape = x≈239 → needs mirror)
        // Both mirrors are therefore the logical inverse of DISPLAY_MIRROR_X/Y.
        touch_ = new I2cLcdTouch(tp_handle, tp_io_handle, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                 DISPLAY_SWAP_XY, DISPLAY_MIRROR_X, !DISPLAY_MIRROR_Y);
        touch_->SetInterruptCallback([this]() -> bool {
            return WaitForTouchEvent();
        });

        touch_->SetGestureCallback([this](TouchGesture gesture, int16_t gx, int16_t gy) {
            switch (gesture) {
                case TOUCH_GESTURE_TAP:
                    HandleTouchTap(gx, gy);
                    break;
                case TOUCH_GESTURE_LONG_PRESS:
                    HandleTouchLongPress();
                    break;
                case TOUCH_GESTURE_SWIPE_UP:
                    HandleTouchSwipeUp();
                    break;
                case TOUCH_GESTURE_SWIPE_DOWN:
                    HandleTouchSwipeDown();
                    break;
                case TOUCH_GESTURE_SWIPE_RIGHT:
                    HandleTouchSwipeRight();
                    break;
                case TOUCH_GESTURE_SWIPE_LEFT:
                    HandleTouchSwipeLeft();
                    break;
                default:
                    break;
            }
        });
    }
#endif

    void InitializeButtons() {
        // Boot/touch input
        boot_button_.OnPressDown([this]() {
            power_save_timer_->WakeUp();
        });

        boot_button_.OnPressUp([this]() {
        });

        boot_button_.OnClick([this]() {
            power_save_timer_->WakeUp();

            // App menu open: click = select
            if (app_menu_visible_) {
                AppMenuSelect();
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

            // Delete confirm dialog: Cham = confirm delete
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
                ESP_LOGI(TAG, "Input tap: show radio station list");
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
                        ESP_LOGI(TAG, "Video paused via tap");
                    } else if (minitv_player_->GetState() == MiniTvState::PAUSED) {
                        minitv_player_->Resume();
                        ESP_LOGI(TAG, "Video resumed via tap");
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
                ESP_LOGI(TAG, "Input tap: stopping streaming music");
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
            // Long press Cham = hide selection panels OR show app menu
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

            // Double-tap: đóng mọi UI và thoát tất cả ứng dụng đang chạy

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
                ESP_LOGI(TAG, "Double-tap: exited all apps");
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
            // Double-click Volume Up = Cycle LED color & random effect
            // Cycle through predefined colors
            static int color_index = 0;
            const uint32_t colors[] = {0xFF1493, 0x00FF88, 0x7B68EE, 0xFFD700, 0x00CED1, 0xFF6B6B};
            uint32_t color = colors[color_index];
            color_index = (color_index + 1) % 6;
            ninja_led_set_color((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
            // Random effect
            led_mode_t modes[] = {LED_MODE_SOLID, LED_MODE_RAINBOW, LED_MODE_BREATHING, LED_MODE_CHASE, LED_MODE_COMET, LED_MODE_SPARKLE};
            int random_mode_idx = esp_random() % 6;
            ninja_led_set_mode(modes[random_mode_idx]);
            ESP_LOGI(TAG, "LED: color=%06X, mode=%d", color, modes[random_mode_idx]);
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

            // === COMBO: Vol+ held + 2x Vol- = xoa file dang chon ===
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
            // Double-click Volume Down = Turn on LED
            led_state_t* led = get_led_state();
            if (led->mode == LED_MODE_OFF || led->brightness == 0) {
                // Turn on with default settings
                if (led->mode == LED_MODE_OFF) ninja_led_set_mode(LED_MODE_SOLID);
                if (led->brightness == 0) ninja_led_set_brightness(50);
                // Set default color if off
                if (led->r == 0 && led->g == 0 && led->b == 0) {
                    ninja_led_set_color(255, 20, 147);  // Hot pink
                }
                ESP_LOGI(TAG, "LED turned ON");
            } else {
                // Turn off
                ninja_led_set_mode(LED_MODE_OFF);
                ESP_LOGI(TAG, "LED turned OFF");
            }
        });
    }

    // ===== SD Music GIF player =====

    void ScanMusicGifs() {
        music_gif_list_.clear();
        DIR* d = opendir("/sdcard");
        if (!d) return;
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_type != DT_REG) continue;
            std::string name(e->d_name);
            if (name.size() < 5) continue;
            std::string lower = name;
            for (auto& c : lower) c = (char)tolower((unsigned char)c);
            if (lower.compare(lower.size() - 4, 4, ".gif") != 0) continue;
            // Accept d1*.gif … d5*.gif
            // Accept d1.gif … d12.gif (any suffix after the number)
            if (lower[0] == 'd') {
                int num = 0, i = 1;
                while (lower[i] >= '0' && lower[i] <= '9') { num = num * 10 + (lower[i] - '0'); i++; }
                if (num >= 1 && num <= 12 && (lower[i] == '.' || lower[i] == '_' || lower[i] == '-'))
                    music_gif_list_.push_back(std::string("/sdcard/") + name);
            }
        }
        closedir(d);
        std::sort(music_gif_list_.begin(), music_gif_list_.end());
        ESP_LOGI(TAG, "ScanMusicGifs: found %d file(s)", (int)music_gif_list_.size());
    }

    void StopMusicGif() {
        if (music_gif_player_) {
            lvgl_port_lock(0);
            music_gif_player_->Stop();
            delete music_gif_player_;
            music_gif_player_ = nullptr;
            if (music_gif_img_) {
                lv_obj_add_flag(music_gif_img_, LV_OBJ_FLAG_HIDDEN);
                lv_image_set_src(music_gif_img_, nullptr);
            }
            lvgl_port_unlock();
        }
        if (music_gif_data_) {
            heap_caps_free(music_gif_data_);
            music_gif_data_ = nullptr;
        }
    }

    void StartMusicGif() {
        if (music_gif_list_.empty()) ScanMusicGifs();
        if (music_gif_list_.empty() || !music_gif_img_) return;

        StopMusicGif();  // clean up previous

        // Build a list sorted by file size so we can skip files too large for available PSRAM
        size_t free_psram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        size_t free_iram  = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "StartMusicGif: free PSRAM=%u free IRAM=%u", (unsigned)free_psram, (unsigned)free_iram);

        // Collect all GIFs that fit in available memory, then pick one at random
        struct GifCandidate { std::string path; size_t sz; bool use_psram; };
        std::vector<GifCandidate> eligible;
        for (const std::string& path : music_gif_list_) {
            FILE* tf = fopen(path.c_str(), "rb");
            if (!tf) continue;
            fseek(tf, 0, SEEK_END);
            size_t sz = (size_t)ftell(tf);
            fclose(tf);
            ESP_LOGI(TAG, "StartMusicGif: checking %s size=%u", path.c_str(), (unsigned)sz);
            if (sz + 4096 <= free_psram)
                eligible.push_back({path, sz, true});
            else if (sz + 4096 <= free_iram)
                eligible.push_back({path, sz, false});
        }
        if (eligible.empty()) {
            ESP_LOGE(TAG, "StartMusicGif: all GIFs too large for available heap (PSRAM=%u)", (unsigned)free_psram);
            return;
        }
        int pick = (int)(esp_random() % eligible.size());
        std::string chosen_path = eligible[pick].path;
        size_t chosen_sz        = eligible[pick].sz;
        bool use_psram          = eligible[pick].use_psram;

        FILE* f = fopen(chosen_path.c_str(), "rb");
        if (!f) { ESP_LOGW(TAG, "StartMusicGif: cannot open %s", chosen_path.c_str()); return; }
        if (use_psram)
            music_gif_data_ = (uint8_t*)heap_caps_malloc(chosen_sz, MALLOC_CAP_SPIRAM);
        else
            music_gif_data_ = (uint8_t*)heap_caps_malloc(chosen_sz, MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT);
        if (!music_gif_data_) {
            fclose(f);
            ESP_LOGE(TAG, "StartMusicGif: alloc failed sz=%u psram=%u", (unsigned)chosen_sz, (unsigned)free_psram);
            return;
        }
        if (fread(music_gif_data_, 1, chosen_sz, f) != chosen_sz) {
            fclose(f); heap_caps_free(music_gif_data_); music_gif_data_ = nullptr; return;
        }
        fclose(f);

        memset(&music_gif_raw_dsc_, 0, sizeof(music_gif_raw_dsc_));
        music_gif_raw_dsc_.data      = music_gif_data_;
        music_gif_raw_dsc_.data_size = chosen_sz;

        lvgl_port_lock(0);
        music_gif_player_ = new LvglGif(&music_gif_raw_dsc_);
        if (!music_gif_player_->IsLoaded()) {
            delete music_gif_player_; music_gif_player_ = nullptr;
            lv_obj_add_flag(music_gif_img_, LV_OBJ_FLAG_HIDDEN);
            lvgl_port_unlock();
            heap_caps_free(music_gif_data_); music_gif_data_ = nullptr;
            ESP_LOGE(TAG, "StartMusicGif: LvglGif load failed for %s", chosen_path.c_str());
            return;
        }
        music_gif_player_->SetFrameCallback([this]() {
            if (music_gif_img_ && music_gif_player_)
                lv_image_set_src(music_gif_img_, music_gif_player_->image_dsc());
        });
        lv_image_set_src(music_gif_img_, music_gif_player_->image_dsc());
        lv_image_set_inner_align(music_gif_img_, LV_IMAGE_ALIGN_CENTER);
        lv_obj_clear_flag(music_gif_img_, LV_OBJ_FLAG_HIDDEN);
        music_gif_player_->Start();
        lvgl_port_unlock();
        ESP_LOGI(TAG, "StartMusicGif: playing %s", chosen_path.c_str());
    }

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
        UpdateNavButtons();
        // Prevent audio power management from disabling codec output while music plays
        Application::GetInstance().GetAudioService().SuspendPowerManagement();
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
                
                // Register with robot control for dance music
                set_music_player_ptr(mp3_player_);

                // Separate silent player for dance system audio (no UI callbacks)
                if (!system_audio_player_) {
                    system_audio_player_ = new Mp3Player(GetAudioCodec());
                    set_system_audio_player_ptr(system_audio_player_);
                }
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
                    UpdateNavButtons();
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
                UpdateNavButtons();
            }
        }
        // Start GIF background (only if we're actually in music mode after setup)
        if (music_mode_) StartMusicGif();
    }

    void StopMusicMode() {
        if (!music_mode_) return;
        StopMusicGif();
        music_mode_ = false;
        UpdateNavButtons();
        // Re-enable audio power management now that music stopped
        Application::GetInstance().GetAudioService().ResumePowerManagement();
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
            // Free the SRAM used by playlist path strings (re-scanned on next StartMusicMode)
            mp3_player_->ClearPlaylist();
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
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = DISPLAY_SPI_SCLK_HZ;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_SPI_HOST, &io_config, &panel_io_));

        ESP_LOGD(TAG, "Install LCD driver ILI9341");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, DISPLAY_INVERT_COLOR));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));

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

        // MCP tool for video stream player (HTTP stream channels from server)
        mcp_server.AddTool(
            "self.stream.control",
            "Mở/tắt ứng dụng xem video stream (kênh video online). "
            "action:open(mở kênh - GỌI NGAY không hỏi thêm), stop(tắt), list(danh sách kênh). "
            "channel:tên/từ khoá kênh hoặc số thứ tự. "
            "Khi user nói 'mở youtube/stream/video online/mở kênh X' -> gọi ngay action:open channel:<từ khoá user đề cập hoặc trống>. "
            "TUYỆT ĐỐI không hỏi thêm, không chờ xác nhận, thực thi luôn.",
            PropertyList({
                Property("action", kPropertyTypeString),
                Property("channel", kPropertyTypeString, std::string("")),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action;
                try { action = properties["action"].value<std::string>(); } catch(...) {}

                if (action == "stop") {
                    if (!stream_mode_ && !stream_selection_mode_) {
                        return std::string("Stream chưa bật");
                    }
                    StopStreamMode();
                    return std::string("Đã tắt stream");
                }

                if (action == "list") {
                    if (stream_channel_names_.empty()) {
                        return std::string("Chưa có danh sách kênh. Hãy dùng action:open để tải.");
                    }
                    std::string list = "Kênh video:\n";
                    for (int i = 0; i < (int)stream_channel_names_.size(); i++) {
                        list += std::to_string(i + 1) + ": " + stream_channel_names_[i] + "\n";
                    }
                    return list;
                }

                // action == "open" (default)
                std::string channel;
                try { channel = properties["channel"].value<std::string>(); } catch(...) {}

                if (channel.empty()) {
                    // No channel specified — open selection UI (fetches channels if needed)
                    if (stream_mode_) return std::string("Stream đang phát rồi");
                    ShowStreamSelection();
                    return std::string("Đang mở ứng dụng stream video...");
                }

                // Channel name/index specified — find and play it
                // If channels not yet loaded, set pending channel and load in background
                if (stream_channel_names_.empty()) {
                    stream_pending_channel_ = channel;
                    ShowStreamSelection();
                    return std::string("Đang tìm kênh '" + channel + "'...");
                }

                // Match channel by name (case-insensitive substring) or 1-based index
                int target_idx = -1;
                // Try numeric index first (all digits)
                bool is_number = !channel.empty();
                for (char ch : channel) { if (!isdigit((unsigned char)ch)) { is_number = false; break; } }
                if (is_number) {
                    int n = atoi(channel.c_str());
                    if (n >= 1 && n <= (int)stream_channel_names_.size()) {
                        target_idx = n - 1;
                    }
                }
                if (target_idx < 0) {
                    // Case-insensitive substring match
                    for (int i = 0; i < (int)stream_channel_names_.size(); i++) {
                        const std::string& name = stream_channel_names_[i];
                        // Simple case-insensitive search using strcasestr-like logic
                        if (name.size() >= channel.size()) {
                            for (size_t s = 0; s <= name.size() - channel.size(); s++) {
                                bool match = true;
                                for (size_t k = 0; k < channel.size(); k++) {
                                    if (tolower((unsigned char)name[s+k]) != tolower((unsigned char)channel[k])) {
                                        match = false; break;
                                    }
                                }
                                if (match) { target_idx = i; break; }
                            }
                        }
                        if (target_idx >= 0) break;
                    }
                }
                if (target_idx < 0) {
                    std::string list = "Không tìm thấy kênh '" + channel + "'. Các kênh có sẵn:\n";
                    for (int i = 0; i < (int)stream_channel_names_.size(); i++) {
                        list += std::to_string(i + 1) + ": " + stream_channel_names_[i] + "\n";
                    }
                    return list;
                }

                if (stream_mode_) StopStreamMode();
                PlayStreamChannel(target_idx);
                return std::string("Đang phát kênh: ") + stream_channel_names_[target_idx];
            }
        );

        // ===== YouTube / video search (mirrors xingzhi-cube-1.54tft behaviour) =====
        mcp_server.AddTool(
            "self.video.search",
            "Tìm video YouTube rồi TỰ ĐỘNG mở app Stream để xem. video_name: từ khoá tìm kiếm. "
            "Khi user yêu cầu xem video/youtube/phim -> gọi ngay tool này không hỏi thêm.",
            PropertyList({
                Property("video_name", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string video_name;
                try { video_name = properties["video_name"].value<std::string>(); } catch(...) {}
                if (video_name.empty()) return std::string("Lỗi: thiếu tên video");

                // Read NVS HERE — MCP callback runs on internal RAM stack, safe for flash ops
                std::string server_url = "http://192.168.0.216:8001";
                {
                    nvs_handle_t nvs_h;
                    if (nvs_open("stream", NVS_READONLY, &nvs_h) == ESP_OK) {
                        size_t slen = 0;
                        if (nvs_get_str(nvs_h, "server_url", nullptr, &slen) == ESP_OK && slen > 0) {
                            char* sbuf = (char*)malloc(slen);
                            if (sbuf && nvs_get_str(nvs_h, "server_url", sbuf, &slen) == ESP_OK)
                                server_url = sbuf;
                            free(sbuf);
                        }
                        nvs_close(nvs_h);
                    }
                }

                // Kick off a background task — only HTTP in this task (safe on PSRAM stack)
                struct SearchCtx { XiaozhiAIIoTEs3n28p* self; std::string query; std::string server_url; };
                auto* ctx = new SearchCtx{this, video_name, server_url};
                xTaskCreateWithCaps([](void* arg) {
                    auto* c = static_cast<SearchCtx*>(arg);
                    auto* self = c->self;
                    std::string query = std::move(c->query);
                    std::string url = std::move(c->server_url);
                    delete c;
                    self->SearchAndPlayYouTube(query, url);
                    vTaskDeleteWithCaps(nullptr);
                }, "yt_search", 6144, ctx, 3, nullptr, MALLOC_CAP_SPIRAM);

                return std::string("Đang tìm video '" + video_name + "'...\nKhi tìm xong bạn vào ứng dụng Stream để xem nhé!");
            }
        );
    }

    // POST /external/search_and_play to the miniZ stream server, then auto-open Stream app.
    void SearchAndPlayYouTube(const std::string& query, const std::string& server_url) {
        std::string post_url = server_url + "/external/search_and_play";
        ESP_LOGI(TAG, "YT search: query='%s' url='%s'", query.c_str(), post_url.c_str());

        std::string json_body = "{\"query\":\"";
        for (char ch : query) {
            if (ch == '"') json_body += "\\\"";
            else if (ch == '\\') json_body += "\\\\";
            else json_body += ch;
        }
        json_body += "\"}"; 

        esp_http_client_config_t cfg = {};
        cfg.url = post_url.c_str();
        cfg.method = HTTP_METHOD_POST;
        cfg.timeout_ms = 15000;
        cfg.buffer_size = 1024;
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            ESP_LOGE(TAG, "YT search: HTTP init failed");
            GetDisplay()->ShowNotification("Loi ket noi server");
            return;
        }

        esp_http_client_set_header(client, "Content-Type", "application/json");
        bool success = false;
        char found_title[128] = {};

        esp_err_t err = esp_http_client_open(client, (int)json_body.size());
        if (err == ESP_OK) {
            esp_http_client_write(client, json_body.c_str(), (int)json_body.size());
            int status = -1;
            esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            if (status == 200) {
                char resp[1024] = {};
                int total = 0;
                while (total < (int)sizeof(resp) - 1) {
                    int r = esp_http_client_read(client, resp + total, sizeof(resp) - 1 - total);
                    if (r <= 0) break;
                    total += r;
                }
                resp[total] = '\0';
                if (strstr(resp, "\"success\":true") || strstr(resp, "\"success\": true")) {
                    success = true;
                    const char* t = strstr(resp, "\"title\":\"");
                    if (t) {
                        t += 9;
                        const char* end = strchr(t, '"');
                        if (end) {
                            int tlen = (int)(end - t);
                            if (tlen >= (int)sizeof(found_title)) tlen = (int)sizeof(found_title) - 1;
                            memcpy(found_title, t, tlen);
                            found_title[tlen] = '\0';
                        }
                    }
                    ESP_LOGI(TAG, "YT search: found '%s'", found_title[0] ? found_title : query.c_str());
                } else {
                    ESP_LOGW(TAG, "YT search: server: %s", resp);
                }
            } else {
                ESP_LOGE(TAG, "YT search: HTTP status=%d", status);
            }
            esp_http_client_close(client);
        }
        esp_http_client_cleanup(client);

        if (!success) {
            GetDisplay()->ShowNotification("Khong tim thay video");
            return;
        }

        // Reset channel cache so Stream app will re-fetch (new video is channel 1)
        stream_channel_names_.clear();
        const char* title_display = found_title[0] ? found_title : query.c_str();
        std::string notif = std::string(title_display).substr(0, 30);
        GetDisplay()->ShowNotification(notif.c_str());
    }

    void InitializeSdCard() {
#ifdef CONFIG_SD_CARD_MMC_INTERFACE
        ESP_LOGI(TAG, "Initializing SDMMC card...");

        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        host.max_freq_khz = SDMMC_FREQ_DEFAULT;

        sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
        slot_config.width = 1;
        slot_config.clk = CARD_SDMMC_CLK_GPIO;
        slot_config.cmd = CARD_SDMMC_CMD_GPIO;
        slot_config.d0 = CARD_SDMMC_D0_GPIO;
#ifdef CARD_SDMMC_BUS_WIDTH_4BIT
        slot_config.width = 4;
        slot_config.d1 = CARD_SDMMC_D1_GPIO;
        slot_config.d2 = CARD_SDMMC_D2_GPIO;
        slot_config.d3 = CARD_SDMMC_D3_GPIO;
#endif
        // Enable internal pull-ups on all SDMMC lines (required when no external pull-ups)
        slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

        esp_vfs_fat_sdmmc_mount_config_t mount_config = {
            .format_if_mount_failed = false,
            .max_files = 20,
            .allocation_unit_size = 16 * 1024,
            .disk_status_check_enable = false,
            .use_one_fat = false,
        };

        sdmmc_card_t* card = nullptr;
        esp_err_t ret = esp_vfs_fat_sdmmc_mount(SDCARD_MOUNT_POINT, &host, &slot_config, &mount_config, &card);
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
        g_sd_mounted = false;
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

    // Public accessor for panel (used by extern "C" Board_ShowImage)
    esp_lcd_panel_handle_t GetPanel() const { return panel_; }

    // Play a specific video file by path (called from web UI / SdPlayer_Play)
    void PlayVideoByPath(const std::string& path) {
        if (!minitv_mode_) StopAllApps();
        // Create player with callbacks if not yet initialized
        if (!minitv_player_) {
            minitv_player_ = new MiniTvPlayer(panel_, GetAudioCodec(), DISPLAY_WIDTH, DISPLAY_HEIGHT);
            minitv_player_->SetRepeatMode(MiniTvRepeatMode::REPEAT_ALL);
            minitv_player_->OnDisplayAcquire([]() { lvgl_port_stop(); });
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
        // Find the requested file in the playlist
        int idx = -1;
        for (int i = 0; i < minitv_player_->GetPlaylistSize(); i++) {
            if (minitv_player_->GetVideoPath(i) == path) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            ESP_LOGE(TAG, "PlayVideoByPath: not in playlist: %s", path.c_str());
            GetDisplay()->ShowNotification("Video not found");
            return;
        }
        PlayVideoAt(idx);
    }

    // Video stream control (called from extern "C" for MCP tool access)
    void VideoInitStreamMiniTv(const std::string& server_url) {
        if (!stream_minitv_) {
            stream_minitv_ = new StreamMiniTv(panel_, GetAudioCodec(), DISPLAY_WIDTH, DISPLAY_HEIGHT);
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

    XiaozhiAIIoTEs3n28p() :
        boot_button_(BOOT_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        g_board_instance = this;
        InitializePowerManager();
        InitializePowerSaveTimer();
        InitializeI2c();
        InitializeSpi();
        InitializeButtons();
        InitializeSt7789Display();
#ifdef CONFIG_TOUCH_PANEL_ENABLE
        InitializeTouch();
#endif
        InitializeSdCard();
        InitializeMusicTools();
        // InitializeRobotControl();  // Robot/LED/IR disabled
        RegisterWifiEventHandler();
        SetupNetworkCallback();
        GetBacklight()->RestoreBrightness();
        CreateMusicDisplay();
        StartMusicDisplayTimer();
        CreateClockDisplay();
        StartClockDisplayTimer();
        CreateNavButtons();   // nav overlay created last → always on top of other panels
    }

    void InitializeRobotControl() {
        ESP_LOGI(TAG, "Initializing robot control...");
        
        // Initialize servos
        robot_control_init();
        robot_initialized_ = true;
        
        // Start robot control task on internal RAM stack, pinned to Core 1.
        // The task waits for Application::Initialize() to finish before
        // enabling RMT peripherals (LED strip / IR receiver) whose ISRs
        // are flash-mapped and crash if the SPI cache is disabled.
        BaseType_t task_ret = xTaskCreatePinnedToCore([](void* arg) {
            // Wait for boot-critical flash operations to complete.
            vTaskDelay(pdMS_TO_TICKS(3000));
            robot_peripherals_late_init();
            robot_control_task(arg);
        }, "robot_task", 8192, nullptr, 5, nullptr, 1);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create robot_task: %d", (int)task_ret);
        }
        
        // Register MCP tools for LLM control
        register_robot_mcp_tools();
        
        ESP_LOGI(TAG, "Robot control initialized");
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
                set_music_player_ptr(mp3_player_);

                // Separate silent player for dance system audio (no UI callbacks)
                if (!system_audio_player_) {
                    system_audio_player_ = new Mp3Player(GetAudioCodec());
                    set_system_audio_player_ptr(system_audio_player_);
                }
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
    }

    static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                   int32_t event_id, void* event_data) {
        auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
        if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
            ESP_LOGI(TAG, "WiFi connected, starting robot webserver...");
            self->StartRobotWebserver();
        } else if (event_base == WIFI_EVENT &&
                   (event_id == WIFI_EVENT_STA_START || event_id == WIFI_EVENT_AP_START)) {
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
            auto* self = static_cast<XiaozhiAIIoTEs3n28p*>(arg);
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
        static Es8311AudioCodec audio_codec(codec_i2c_bus_, AUDIO_CODEC_I2C_NUM,
            AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, true, true);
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

#ifdef CONFIG_TOUCH_PANEL_ENABLE
    virtual LcdTouch* GetTouch() {
        return touch_;
    }
#endif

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
    }

    virtual bool IsWalkieActive() override {
        return false;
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
    auto& board = static_cast<XiaozhiAIIoTEs3n28p&>(Board::GetInstance());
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
    auto& board = static_cast<XiaozhiAIIoTEs3n28p&>(Board::GetInstance());
    return board.AlbumWebIsActive();
}

int board_album_get_index(void) {
    auto& board = static_cast<XiaozhiAIIoTEs3n28p&>(Board::GetInstance());
    return board.AlbumWebGetIndex();
}

int board_album_get_count(void) {
    auto& board = static_cast<XiaozhiAIIoTEs3n28p&>(Board::GetInstance());
    return board.AlbumWebGetCount();
}

} // extern "C" album

// ====== SD Player C interface for webserver ======

extern "C" {

void SdPlayer_Init(void) {
    // Called from board constructor after SD init
    // g_sd_player set by board code
}

int SdPlayer_Play(const char* filepath) {
    if (!filepath) return 0;

    // Route .avi files to the MiniTV video player (full video + audio)
    std::string path(filepath);
    if (path.length() >= 4) {
        std::string ext = path.substr(path.length() - 4);
        // tolower the extension in-place
        for (char& c : ext) c = (char)tolower((unsigned char)c);
        if (ext == ".avi" && g_board_instance) {
            g_board_instance->PlayVideoByPath(path);
            return 1;
        }
    }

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

// Forward declaration for play dead trigger (defined in webserver.c)
extern "C" void trigger_play_dead(void);

void send_text_to_ai(const char* text) {
    if (!text || strlen(text) == 0) {
        ESP_LOGW(TAG, "send_text_to_ai: empty text");
        return;
    }
    
    // ===== LOCAL KEYWORD DETECTION: Shoot → Play Dead =====
    // Check for shoot/kill target words BEFORE sending to server
    // This gives instant response without network latency
    {
        std::string lower_text(text);
        for (auto& c : lower_text) c = tolower(c);
        
        // Vietnamese & English shoot keywords
        const char* shoot_keywords[] = {
            "bắn", "ban", "pằng", "pang", "bang",
            "shoot", "shot", "fire",
            "giả chết", "gia chet", "play dead",
            "chết đi", "chet di", "ngã xuống", "nga xuong",
            "súng nè", "sung ne", "bằng bằng", "bang bang",
            "die", "kill",
            NULL
        };
        
        for (int i = 0; shoot_keywords[i] != NULL; i++) {
            if (lower_text.find(shoot_keywords[i]) != std::string::npos) {
                ESP_LOGI(TAG, "🔫 SHOOT detected! keyword='%s' in '%s' → Play Dead!", shoot_keywords[i], text);
                
                // Add to chat history
                add_chat_message("user", text);
                add_chat_message("assistant", "Aaah! 😱💥 *nghiêng phải*");
                
                // Show on display
                auto& board = Board::GetInstance();
                auto display = board.GetDisplay();
                auto& app = Application::GetInstance();
                app.PlaySound(Lang::Sounds::OGG_EXCLAMATION);
                app.Schedule([display]() {
                    display->SetChatMessage("assistant", "Aaah! 😱💥");
                });
                
                // Trigger play dead animation immediately
                trigger_play_dead();
                return;  // Don't send to server
            }
        }
    }
    // ===== END LOCAL KEYWORD DETECTION =====
    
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

// Helper: Blit RGB565 buffer to LCD panel in DMA-safe strips
static void ShowImage_BlitToPanel(esp_lcd_panel_handle_t panel,
                                   const uint16_t* rgb565, int w, int h) {
    const int DMA_ROWS = 4;
    uint16_t* dma_buf = (uint16_t*)heap_caps_malloc(
        (size_t)w * DMA_ROWS * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!dma_buf) { ESP_LOGE(TAG, "ShowImage: DMA buf alloc failed"); return; }

    for (int y = 0; y < h; y += DMA_ROWS) {
        int rows = std::min(DMA_ROWS, h - y);
        memcpy(dma_buf, rgb565 + y * w, (size_t)w * rows * 2);
        esp_lcd_panel_draw_bitmap(panel, 0, y, w, y + rows, dma_buf);
    }
    heap_caps_free(dma_buf);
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

    bool ok = ShowImage_DecodeJpeg(jpeg_data, (size_t)jpeg_size, rgb565, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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

    bool ok = ShowImage_DecodeJpeg(jpeg_data, (size_t)jpeg_size, rgb565, DISPLAY_WIDTH, DISPLAY_HEIGHT);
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

DECLARE_BOARD(XiaozhiAIIoTEs3n28p);
