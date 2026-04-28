#ifndef _STREAM_MINITV_H_
#define _STREAM_MINITV_H_

#include <string>
#include <vector>
#include <functional>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_lcd_panel_ops.h>
#include <esp_ae_rate_cvt.h>
#include <esp_http_client.h>

class AudioCodec;

struct StreamChannel {
    std::string name;
    int audio_length;
    int frame_count;
    int duration_ms;
};

class StreamMiniTv {
public:
    StreamMiniTv(esp_lcd_panel_handle_t panel, AudioCodec* codec,
                 int display_width, int display_height);
    ~StreamMiniTv();

    void SetServerUrl(const std::string& url) { server_url_ = url; }

    // Fetch channel list from server. Returns number of channels.
    int FetchChannels();

    // Play a channel by index
    bool Play(int channel_index);
    void Stop();
    void Next();
    void Previous();

    // State
    bool IsPlaying() const { return playing_; }
    int GetChannelCount() const { return channels_.size(); }
    int GetCurrentChannel() const { return current_channel_; }
    std::string GetChannelName(int idx) const {
        if (idx < 0 || idx >= (int)channels_.size()) return "";
        return channels_[idx].name;
    }

    // Callbacks
    void OnDisplayAcquire(std::function<void()> cb) { on_display_acquire_ = cb; }
    void OnDisplayRelease(std::function<void()> cb) { on_display_release_ = cb; }
    void OnError(std::function<void(const std::string&)> cb) { on_error_ = cb; }
    void OnPlaybackFinished(std::function<void()> cb) { on_finished_ = cb; }

private:
    esp_lcd_panel_handle_t panel_;
    AudioCodec* codec_;
    int display_width_;
    int display_height_;

    std::string server_url_ = "http://192.168.0.216:8001";
    std::vector<StreamChannel> channels_;
    int current_channel_ = 0;

    volatile bool playing_ = false;
    volatile bool stop_requested_ = false;

    // Tasks
    TaskHandle_t video_task_ = nullptr;
    TaskHandle_t audio_task_ = nullptr;
    void* video_stack_buf_ = nullptr;
    void* video_tcb_buf_ = nullptr;
    void* audio_stack_buf_ = nullptr;
    void* audio_tcb_buf_ = nullptr;

    // Audio-video sync
    volatile int64_t audio_time_ms_ = 0;
    volatile int64_t audio_update_wall_ms_ = 0;  // wall-clock time of last audio_time_ms_ update
    volatile int audio_pos_ = 0;  // byte position in audio stream

    // Resampler
    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    int resampler_src_rate_ = 0;

    // Callbacks
    std::function<void()> on_display_acquire_;
    std::function<void()> on_display_release_;
    std::function<void(const std::string&)> on_error_;
    std::function<void()> on_finished_;

    void CleanupTasks();
    static void VideoTask(void* param);
    static void AudioTask(void* param);
};

#endif // _STREAM_MINITV_H_
