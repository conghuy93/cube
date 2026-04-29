/*
 * Stream MiniTV — HTTP streaming video player for ESP32
 * Fetches JPEG frames and PCM u8 audio from a video server.
 * Server API:
 *   GET /channel_info         → JSON array [{name, audio_length, frame_count, duration_ms}]
 *   GET /frame/<ch>/<ms>      → JPEG image (240×240)
 *   GET /audio/<ch>/<start>/<length>  → raw PCM u8 bytes (16kHz mono)
 */

#include "stream_minitv.h"

#include <cstring>
#include <cmath>
#include <algorithm>
#include <vector>
#include <string>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_jpeg_dec.h>
#include <freertos/idf_additions.h>
#include <cJSON.h>

#include "../../audio/audio_codec.h"
#include <esp_wifi.h>

static const char* TAG = "StreamTV";

#define VIDEO_TASK_STACK_SIZE  (10 * 1024)
#define AUDIO_TASK_STACK_SIZE  (16 * 1024)  // 16KB: persistent HTTP client needs extra stack
#define AUDIO_CHUNK_BYTES      (32 * 1024)  // fetch 32KB audio per HTTP request (~2s @ 16kHz u8)
#define HTTP_TIMEOUT_MS        5000

// ─── Constructor / Destructor ──────────────────────────────────

StreamMiniTv::StreamMiniTv(esp_lcd_panel_handle_t panel, AudioCodec* codec,
                           int display_width, int display_height)
    : panel_(panel), codec_(codec),
      display_width_(display_width), display_height_(display_height)
{
}

StreamMiniTv::~StreamMiniTv()
{
    Stop();
}

// ─── HTTP helpers ──────────────────────────────────────────────

// Simple HTTP GET returning body as string
static std::string http_get_string(const std::string& url, int timeout_ms = HTTP_TIMEOUT_MS)
{
    std::string result;

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = timeout_ms;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;
    config.skip_cert_common_name_check = true;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "http_get_string: failed to init client for %s", url.c_str());
        return result;
    }

    esp_http_client_set_header(client, "User-Agent", "ESP32-StreamTV/1.0");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "http_get_string: open failed %s => %s (0x%x)", url.c_str(), esp_err_to_name(err), err);
        esp_http_client_cleanup(client);
        return result;
    }

    int content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGE(TAG, "http_get_string: HTTP %d for %s", status, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return result;
    }
    ESP_LOGD(TAG, "http_get_string: %s => %d bytes", url.c_str(), content_length);

    char buf[1024];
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

// HTTP GET returning binary data into a pre-allocated PSRAM buffer.
// Returns bytes read, or 0 on error.
static int http_get_binary(const std::string& url, uint8_t* buf, int buf_size,
                           int timeout_ms = HTTP_TIMEOUT_MS)
{
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = timeout_ms;
    config.buffer_size = 4096;
    config.buffer_size_tx = 1024;
    config.skip_cert_common_name_check = true;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "http_get_binary: failed to init client");
        return 0;
    }

    esp_http_client_set_header(client, "User-Agent", "ESP32-StreamTV/1.0");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "http_get_binary: open failed %s => %s (0x%x)", url.c_str(), esp_err_to_name(err), err);
        esp_http_client_cleanup(client);
        return 0;
    }

    int content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGE(TAG, "http_get_binary: HTTP %d for %s", status, url.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return 0;
    }

    int total = 0;
    while (total < buf_size) {
        int read_len = esp_http_client_read(client, (char*)(buf + total), buf_size - total);
        if (read_len <= 0) break;
        total += read_len;
        if (content_length > 0 && total >= content_length) break;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return total;
}

// ─── Fetch channel list ────────────────────────────────────────

int StreamMiniTv::FetchChannels()
{
    channels_.clear();

    std::string url = server_url_ + "/channel_info";
    ESP_LOGI(TAG, "Fetching channels from %s", url.c_str());

    std::string body = http_get_string(url, 10000);
    if (body.empty()) {
        ESP_LOGE(TAG, "Failed to fetch channel info");
        return 0;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (!root || !cJSON_IsArray(root)) {
        ESP_LOGE(TAG, "Invalid channel info JSON");
        if (root) cJSON_Delete(root);
        return 0;
    }

    int count = cJSON_GetArraySize(root);
    for (int i = 0; i < count; i++) {
        cJSON* item = cJSON_GetArrayItem(root, i);
        StreamChannel ch;
        cJSON* name = cJSON_GetObjectItem(item, "name");
        cJSON* audio_len = cJSON_GetObjectItem(item, "audio_length");
        cJSON* frame_cnt = cJSON_GetObjectItem(item, "frame_count");
        cJSON* dur = cJSON_GetObjectItem(item, "duration_ms");

        ch.name = (name && cJSON_IsString(name)) ? name->valuestring : "Unknown";
        ch.audio_length = (audio_len && cJSON_IsNumber(audio_len)) ? audio_len->valueint : 0;
        ch.frame_count = (frame_cnt && cJSON_IsNumber(frame_cnt)) ? frame_cnt->valueint : 0;
        ch.duration_ms = (dur && cJSON_IsNumber(dur)) ? dur->valueint : 0;

        channels_.push_back(ch);
        ESP_LOGI(TAG, "Channel %d: %s (%d frames, %ds)",
                 i, ch.name.c_str(), ch.frame_count, ch.duration_ms / 1000);
    }

    cJSON_Delete(root);
    return channels_.size();
}

// ─── Playback control ──────────────────────────────────────────

bool StreamMiniTv::Play(int channel_index)
{
    Stop();

    if (channel_index < 0 || channel_index >= (int)channels_.size()) {
        ESP_LOGE(TAG, "Invalid channel index %d", channel_index);
        return false;
    }

    current_channel_ = channel_index;
    stop_requested_ = false;
    playing_ = true;
    audio_time_ms_ = 0;
    audio_pos_ = 0;

    ESP_LOGI(TAG, "Playing channel %d: %s", channel_index,
             channels_[channel_index].name.c_str());

    // Create video task — stack in PSRAM, TCB in internal RAM
    video_stack_buf_ = heap_caps_malloc(VIDEO_TASK_STACK_SIZE, MALLOC_CAP_SPIRAM);
    video_tcb_buf_ = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (video_stack_buf_ && video_tcb_buf_) {
        video_task_ = xTaskCreateStaticPinnedToCore(
            VideoTask, "stv_video", VIDEO_TASK_STACK_SIZE,
            this, 3, (StackType_t*)video_stack_buf_,
            (StaticTask_t*)video_tcb_buf_, 1);
    } else {
        ESP_LOGE(TAG, "Failed to allocate video task memory");
        if (video_stack_buf_) { heap_caps_free(video_stack_buf_); video_stack_buf_ = nullptr; }
        if (video_tcb_buf_)  { heap_caps_free(video_tcb_buf_);  video_tcb_buf_ = nullptr; }
        playing_ = false;
        return false;
    }

    // Create audio task
    if (channels_[channel_index].audio_length > 0) {
        audio_stack_buf_ = heap_caps_malloc(AUDIO_TASK_STACK_SIZE, MALLOC_CAP_SPIRAM);
        audio_tcb_buf_ = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (audio_stack_buf_ && audio_tcb_buf_) {
            audio_task_ = xTaskCreateStaticPinnedToCore(
                AudioTask, "stv_audio", AUDIO_TASK_STACK_SIZE,
                this, 5, (StackType_t*)audio_stack_buf_,
                (StaticTask_t*)audio_tcb_buf_, 0);
        } else {
            ESP_LOGW(TAG, "Failed to allocate audio task memory, playing without audio");
            if (audio_stack_buf_) { heap_caps_free(audio_stack_buf_); audio_stack_buf_ = nullptr; }
            if (audio_tcb_buf_)  { heap_caps_free(audio_tcb_buf_);  audio_tcb_buf_ = nullptr; }
        }
    }

    return true;
}

void StreamMiniTv::Stop()
{
    if (!playing_) return;

    ESP_LOGI(TAG, "Stopping...");
    stop_requested_ = true;

    // Wait for tasks to finish
    int timeout = 50; // 5s
    while ((video_task_ || audio_task_) && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    CleanupTasks();
    playing_ = false;
    stop_requested_ = false;
    ESP_LOGI(TAG, "Stopped");
}

void StreamMiniTv::Next()
{
    if (channels_.empty()) return;
    int next = (current_channel_ + 1) % channels_.size();
    Stop();
    Play(next);
}

void StreamMiniTv::Previous()
{
    if (channels_.empty()) return;
    int prev = (current_channel_ - 1 + channels_.size()) % channels_.size();
    Stop();
    Play(prev);
}

void StreamMiniTv::CleanupTasks()
{
    video_task_ = nullptr;
    if (video_stack_buf_) { heap_caps_free(video_stack_buf_); video_stack_buf_ = nullptr; }
    if (video_tcb_buf_)   { heap_caps_free(video_tcb_buf_);   video_tcb_buf_ = nullptr; }

    audio_task_ = nullptr;
    if (audio_stack_buf_) { heap_caps_free(audio_stack_buf_); audio_stack_buf_ = nullptr; }
    if (audio_tcb_buf_)   { heap_caps_free(audio_tcb_buf_);   audio_tcb_buf_ = nullptr; }

    if (resampler_) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
        resampler_src_rate_ = 0;
    }
}

// ─── Video Task ───────────────────────────────────────────────

void StreamMiniTv::VideoTask(void* param)
{
    StreamMiniTv* self = (StreamMiniTv*)param;

    // Acquire display (pause LVGL for entire playback)
    if (self->on_display_acquire_) self->on_display_acquire_();
    vTaskDelay(pdMS_TO_TICKS(50));

    int ch = self->current_channel_;
    const auto& channel = self->channels_[ch];
    int frame_ms = (channel.frame_count > 0 && channel.duration_ms > 0)
        ? channel.duration_ms / channel.frame_count
        : 67; // default ~15fps

    // ── Double-decode ping-pong buffers (fetch frame N+1 while displaying frame N) ──
    ESP_LOGI(TAG, "VideoTask: free PSRAM=%u, free internal=%u, free DMA=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    uint8_t*  frame_buf  = (uint8_t*)heap_caps_malloc(64 * 1024, MALLOC_CAP_SPIRAM);
    size_t    out_bytes  = self->display_width_ * self->display_height_ * 2;
    uint16_t* decoded[2] = {
        (uint16_t*)heap_caps_aligned_alloc(16, out_bytes, MALLOC_CAP_SPIRAM),
        (uint16_t*)heap_caps_aligned_alloc(16, out_bytes, MALLOC_CAP_SPIRAM),
    };
    // 20 rows per SPI transaction — 3× fewer DMA calls than default 4 rows
    // Try 20 rows first, fall back to 4 rows if internal SRAM is too fragmented.
    int dma_line_rows = 20;
    uint16_t* dma_buf = (uint16_t*)heap_caps_malloc(
        self->display_width_ * dma_line_rows * sizeof(uint16_t),
        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!dma_buf) {
        dma_line_rows = 8;
        dma_buf = (uint16_t*)heap_caps_malloc(
            self->display_width_ * dma_line_rows * sizeof(uint16_t),
            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    if (!dma_buf) {
        dma_line_rows = 4;
        dma_buf = (uint16_t*)heap_caps_malloc(
            self->display_width_ * dma_line_rows * sizeof(uint16_t),
            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    ESP_LOGI(TAG, "DMA buf: %d rows (%u bytes)", dma_line_rows,
             (unsigned)(self->display_width_ * dma_line_rows * sizeof(uint16_t)));

    if (!frame_buf || !decoded[0] || !decoded[1] || !dma_buf) {
        ESP_LOGE(TAG, "Failed to allocate video buffers: frame=%p dec0=%p dec1=%p dma=%p",
                 frame_buf, decoded[0], decoded[1], dma_buf);
        if (self->on_error_) self->on_error_("Video buffer allocation failed");
        heap_caps_free(frame_buf);
        if (decoded[0]) heap_caps_free(decoded[0]);
        if (decoded[1]) heap_caps_free(decoded[1]);
        heap_caps_free(dma_buf);
        if (self->on_display_release_) self->on_display_release_();
        self->video_task_ = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    // ── Persistent HTTP client — reuses TCP connection between frame fetches ──
    esp_http_client_config_t http_cfg = {};
    http_cfg.url               = self->server_url_.c_str();
    http_cfg.timeout_ms        = HTTP_TIMEOUT_MS;
    http_cfg.buffer_size       = 8192;
    http_cfg.buffer_size_tx    = 512;
    http_cfg.keep_alive_enable = true;
    http_cfg.skip_cert_common_name_check = true;
    esp_http_client_handle_t http_client = esp_http_client_init(&http_cfg);

    jpeg_dec_config_t jpeg_cfg = DEFAULT_JPEG_DEC_CONFIG();
    jpeg_cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    jpeg_cfg.rotate = JPEG_ROTATE_0D;

    // ── Helper: fetch one JPEG frame and decode into dst ──────────────────────
    struct FrameInfo { int w, h; };
    auto fetch_decode = [&](int frame_idx, uint16_t* dst) -> FrameInfo {
        if (!http_client) return {0, 0};
        char url[256];
        snprintf(url, sizeof(url), "%s/frame/%d/%d",
                 self->server_url_.c_str(), ch, frame_idx * frame_ms);

        esp_http_client_set_url(http_client, url);
        esp_err_t err = esp_http_client_open(http_client, 0);
        if (err != ESP_OK) {
            // Connection dropped — recreate and retry once
            esp_http_client_cleanup(http_client);
            http_client = esp_http_client_init(&http_cfg);
            if (!http_client) return {0, 0};
            esp_http_client_set_url(http_client, url);
            err = esp_http_client_open(http_client, 0);
            if (err != ESP_OK) return {0, 0};
        }

        int content_len = esp_http_client_fetch_headers(http_client);
        int status = esp_http_client_get_status_code(http_client);
        if (status != 200) {
            esp_http_client_close(http_client);
            return {0, 0};
        }

        int total = 0;
        while (total < 64 * 1024) {
            int r = esp_http_client_read(http_client, (char*)(frame_buf + total), 64 * 1024 - total);
            if (r <= 0) break;
            total += r;
            if (content_len > 0 && total >= content_len) break;
        }
        esp_http_client_close(http_client);
        if (total <= 0) return {0, 0};

        jpeg_dec_handle_t jpeg_dec = nullptr;
        if (jpeg_dec_open(&jpeg_cfg, &jpeg_dec) != JPEG_ERR_OK) return {0, 0};
        jpeg_dec_io_t io = {};
        io.inbuf     = frame_buf;
        io.inbuf_len = total;
        jpeg_dec_header_info_t hdr = {};
        if (jpeg_dec_parse_header(jpeg_dec, &io, &hdr) != JPEG_ERR_OK) {
            jpeg_dec_close(jpeg_dec);
            return {0, 0};
        }
        io.outbuf = (uint8_t*)dst;
        jpeg_error_t ret = jpeg_dec_process(jpeg_dec, &io);
        jpeg_dec_close(jpeg_dec);
        return (ret == JPEG_ERR_OK) ? FrameInfo{hdr.width, hdr.height} : FrameInfo{0, 0};
    };

    // ── Helper: blit decoded RGB565 frame to LCD ──────────────────────────────
    auto draw_frame = [&](uint16_t* src, int img_w, int img_h) {
        if (img_w <= 0 || img_h <= 0) return;
        int draw_w   = std::min(img_w, self->display_width_);
        int draw_h   = std::min(img_h, self->display_height_);
        int x_offset = (self->display_width_  - draw_w) / 2;
        int y_offset = (self->display_height_ - draw_h) / 2;
        for (int y = 0; y < draw_h; y += dma_line_rows) {
            int h = std::min(dma_line_rows, draw_h - y);
            memcpy(dma_buf, src + y * img_w, draw_w * h * sizeof(uint16_t));
            esp_lcd_panel_draw_bitmap(self->panel_,
                x_offset, y_offset + y,
                x_offset + draw_w, y_offset + y + h,
                dma_buf);
        }
    };

    bool has_audio = (channel.audio_length > 0 && self->audio_task_ != nullptr);
    int64_t start_time = esp_timer_get_time() / 1000;
    int frame_count = 1;

    // ── Pre-fetch first frame before entering the loop ────────────────────────
    int cur = 0;
    FrameInfo cur_info = fetch_decode(frame_count, decoded[cur]);

    ESP_LOGI(TAG, "Video task started, ch=%d, frame_ms=%d, has_audio=%d",
             ch, frame_ms, has_audio);

    while (!self->stop_requested_) {
        // 1. Display the already-decoded frame immediately
        draw_frame(decoded[cur], cur_info.w, cur_info.h);

        // 2. Determine next frame index
        int next_frame = frame_count + 1;
        bool looped = false;
        if ((int64_t)next_frame * frame_ms > channel.duration_ms) {
            next_frame = 1;
            looped = true;
        }

        // 3. Fetch + decode NEXT frame — overlaps with the sync-wait below
        int nxt = 1 - cur;
        FrameInfo nxt_info = fetch_decode(next_frame, decoded[nxt]);

        // 4. Wait until audio time (or wall clock) reaches current frame's display deadline
        int64_t frame_target_ms = (int64_t)frame_count * frame_ms;
        if (has_audio) {
            while (!self->stop_requested_) {
                // Interpolate: last known audio pos + wall-clock elapsed since that update.
                // This keeps sync smooth even when audio_time_ms_ updates in large chunks.
                int64_t a_base  = self->audio_time_ms_;
                int64_t a_wall  = self->audio_update_wall_ms_;
                int64_t elapsed = (a_wall > 0) ? (esp_timer_get_time() / 1000 - a_wall) : 0;
                if (a_base + elapsed >= frame_target_ms) break;
                vTaskDelay(pdMS_TO_TICKS(2));
            }
        } else {
            int64_t now_ms     = esp_timer_get_time() / 1000;
            int64_t target_abs = start_time + frame_target_ms;
            if (now_ms < target_abs) vTaskDelay(pdMS_TO_TICKS(target_abs - now_ms));
            else vTaskDelay(1);
        }

        // 5. Advance; handle loop reset
        if (looped) {
            start_time                  = esp_timer_get_time() / 1000;
            self->audio_pos_            = 0;
            self->audio_time_ms_        = 0;
            self->audio_update_wall_ms_ = start_time;
        }
        frame_count = next_frame;
        cur         = nxt;
        cur_info    = nxt_info;
    }

    int64_t elapsed_ms = (esp_timer_get_time() / 1000) - start_time;
    float actual_fps = (elapsed_ms > 0) ? (1000.0f * frame_count / elapsed_ms) : 0.0f;
    ESP_LOGI(TAG, "Video done: %d frames, %.1f FPS", frame_count, actual_fps);

    heap_caps_free(frame_buf);
    heap_caps_free(decoded[0]);
    heap_caps_free(decoded[1]);
    heap_caps_free(dma_buf);
    esp_http_client_cleanup(http_client);

    if (self->on_display_release_) self->on_display_release_();
    self->video_task_ = nullptr;
    if (!self->stop_requested_ && self->on_finished_) self->on_finished_();
    vTaskDelete(nullptr);
}

// ─── Audio Task ───────────────────────────────────────────────

void StreamMiniTv::AudioTask(void* param)
{
    StreamMiniTv* self = (StreamMiniTv*)param;

    int ch = self->current_channel_;
    const auto& channel = self->channels_[ch];
    int total_audio_bytes = channel.audio_length;
    int src_rate = 16000; // Server outputs 16kHz PCM u8 mono

    ESP_LOGI(TAG, "Audio task started, ch=%d, audio_length=%d bytes, src_rate=%d",
             ch, total_audio_bytes, src_rate);

    self->codec_->EnableOutput(true);
    int target_rate = self->codec_->output_sample_rate();

    // Setup resampler if needed
    if (src_rate != target_rate) {
        esp_ae_rate_cvt_cfg_t cfg = {};
        cfg.src_rate = (uint32_t)src_rate;
        cfg.dest_rate = (uint32_t)target_rate;
        cfg.channel = 1;
        cfg.bits_per_sample = ESP_AE_BIT16;
        cfg.complexity = 2;
        cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
        if (esp_ae_rate_cvt_open(&cfg, &self->resampler_) == ESP_OK) {
            self->resampler_src_rate_ = src_rate;
            ESP_LOGI(TAG, "Resampler: %d -> %d Hz", src_rate, target_rate);
        }
    }

    // Audio fetch buffer
    uint8_t* audio_buf = (uint8_t*)heap_caps_malloc(AUDIO_CHUNK_BYTES, MALLOC_CAP_SPIRAM);
    // Pre-allocate PCM + resample buffers in PSRAM (avoid repeated malloc on internal SRAM)
    int16_t* pcm_buf = (int16_t*)heap_caps_malloc(AUDIO_CHUNK_BYTES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    // Query resampler for exact max output samples, then add margin
    int resample_max = 0;
    int16_t* resample_buf = nullptr;
    if (self->resampler_) {
        uint32_t query_max = 0;
        esp_ae_rate_cvt_get_max_out_sample_num(self->resampler_, AUDIO_CHUNK_BYTES, &query_max);
        resample_max = (int)query_max + 256;  // safety margin
        resample_buf = (int16_t*)heap_caps_malloc(resample_max * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    }
    if (!audio_buf || !pcm_buf || (self->resampler_ && !resample_buf)) {
        ESP_LOGE(TAG, "Audio buffer alloc failed");
        heap_caps_free(audio_buf);
        heap_caps_free(pcm_buf);
        heap_caps_free(resample_buf);
        self->audio_task_ = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    // ── Persistent HTTP client for audio — reuses TCP connection across chunks ──
    esp_http_client_config_t audio_http_cfg = {};
    audio_http_cfg.url                      = self->server_url_.c_str();
    audio_http_cfg.timeout_ms               = HTTP_TIMEOUT_MS;
    audio_http_cfg.buffer_size              = 8192;
    audio_http_cfg.buffer_size_tx           = 512;
    audio_http_cfg.keep_alive_enable        = true;
    audio_http_cfg.skip_cert_common_name_check = true;
    esp_http_client_handle_t audio_client   = esp_http_client_init(&audio_http_cfg);

    int64_t total_output_samples = 0;
    self->audio_update_wall_ms_ = esp_timer_get_time() / 1000;

    while (!self->stop_requested_) {
        int pos = self->audio_pos_;
        if (pos >= total_audio_bytes) {
            // Audio finished — loop
            self->audio_pos_ = 0;
            self->audio_time_ms_ = 0;
            self->audio_update_wall_ms_ = esp_timer_get_time() / 1000;
            total_output_samples = 0;
            pos = 0;
        }

        int chunk_len = std::min(AUDIO_CHUNK_BYTES, total_audio_bytes - pos);
        if (chunk_len <= 0) break;

        // Fetch PCM u8 audio chunk via persistent connection (no TCP reconnect)
        char url[256];
        snprintf(url, sizeof(url), "%s/audio/%d/%d/%d",
                 self->server_url_.c_str(), ch, pos, chunk_len);

        int got = 0;
        if (audio_client) {
            esp_http_client_set_url(audio_client, url);
            esp_err_t aerr = esp_http_client_open(audio_client, 0);
            if (aerr != ESP_OK) {
                // TCP connection dropped — reconnect once
                esp_http_client_cleanup(audio_client);
                audio_client = esp_http_client_init(&audio_http_cfg);
                if (audio_client) {
                    esp_http_client_set_url(audio_client, url);
                    aerr = esp_http_client_open(audio_client, 0);
                }
            }
            if (aerr == ESP_OK && audio_client) {
                int content_len = esp_http_client_fetch_headers(audio_client);
                int status = esp_http_client_get_status_code(audio_client);
                if (status == 200) {
                    while (got < chunk_len) {
                        int r = esp_http_client_read(audio_client,
                                    (char*)(audio_buf + got), chunk_len - got);
                        if (r <= 0) break;
                        got += r;
                        if (content_len > 0 && got >= content_len) break;
                    }
                }
                esp_http_client_close(audio_client);
            }
        }
        if (got <= 0) {
            ESP_LOGW(TAG, "Failed to fetch audio at pos=%d", pos);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        self->audio_pos_ = pos + got;

        // Convert PCM u8 → signed 16-bit (using pre-allocated PSRAM buffer)
        int num_samples = got;
        for (int i = 0; i < num_samples; i++) {
            pcm_buf[i] = ((int16_t)audio_buf[i] - 128) << 8;
        }

        // LED energy visualization
        {
            int64_t sum_sq = 0;
            for (int i = 0; i < num_samples; i++) {
                int32_t s = pcm_buf[i];
                sum_sq += s * s;
            }
            float rms = sqrtf((float)sum_sq / num_samples);
            float energy_val = rms / 12000.0f;
            if (energy_val > 1.0f) energy_val = 1.0f;
        }

        // Resample if needed
        if (self->resampler_) {
            uint32_t max_out = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(self->resampler_, num_samples, &max_out);
            if ((int)max_out > resample_max) max_out = (uint32_t)resample_max;
            uint32_t actual_out = max_out;
            esp_ae_rate_cvt_process(self->resampler_,
                (esp_ae_sample_t)pcm_buf, num_samples,
                (esp_ae_sample_t)resample_buf, &actual_out);

            self->codec_->OutputData(resample_buf, actual_out);
            total_output_samples += actual_out;
        } else {
            self->codec_->OutputData(pcm_buf, num_samples);
            total_output_samples += num_samples;
        }

        self->audio_time_ms_ = 1000LL * total_output_samples / target_rate;
        self->audio_update_wall_ms_ = esp_timer_get_time() / 1000;
    }

    if (audio_client) esp_http_client_cleanup(audio_client);
    heap_caps_free(audio_buf);
    heap_caps_free(pcm_buf);
    heap_caps_free(resample_buf);

    if (self->resampler_) {
        esp_ae_rate_cvt_close(self->resampler_);
        self->resampler_ = nullptr;
        self->resampler_src_rate_ = 0;
    }

    ESP_LOGI(TAG, "Audio task finished");
    self->audio_task_ = nullptr;
    vTaskDelete(nullptr);
}
