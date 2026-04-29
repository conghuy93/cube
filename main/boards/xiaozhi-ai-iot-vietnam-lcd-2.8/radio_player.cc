/*
 * Radio Player - C API implementation wrapping RadioService
 * Delegates to RadioService for channel management and StreamPlayer for playback
 */
#include "radio_player.h"
#include "radio_service.h"

#include <esp_log.h>
#include <cstring>

static const char* TAG = "RadioPlayer";
static RadioService* s_service = nullptr;
static int s_current_station = -1;
static float s_volume_gain = 1.0f;

// Temporary buffers for returning C strings
static char s_name_buf[128];
static char s_desc_buf[128];

extern "C" {

void RadioPlayer_Init(void* audio_codec) {
    if (s_service) return;
    s_service = new RadioService();
    if (!s_service->Initialize()) {
        ESP_LOGE(TAG, "RadioService initialization failed");
        delete s_service;
        s_service = nullptr;
        return;
    }
    ESP_LOGI(TAG, "RadioPlayer initialized with %d channels",
             (int)s_service->GetChannels().size());
}

void RadioPlayer_Deinit(void) {
    if (s_service) {
        s_service->Stop();
        delete s_service;
        s_service = nullptr;
    }
    s_current_station = -1;
}

int RadioPlayer_PlayStation(int index) {
    if (!s_service) {
        RadioPlayer_Init(nullptr);
        if (!s_service) return 0;
    }
    
    if (index < 0 || index >= (int)s_service->GetChannels().size()) {
        ESP_LOGW(TAG, "Station index %d out of range", index);
        return 0;
    }
    
    bool ok = s_service->PlayChannelByIndex((size_t)index);
    if (ok) {
        s_current_station = index;
    }
    return ok ? 1 : 0;
}

void RadioPlayer_Stop(void) {
    if (s_service) {
        s_service->Stop();
    }
    s_current_station = -1;
}

void RadioPlayer_Next(void) {
    if (!s_service) return;
    int count = (int)s_service->GetChannels().size();
    if (count == 0) return;
    int next = (s_current_station + 1) % count;
    RadioPlayer_PlayStation(next);
}

void RadioPlayer_Previous(void) {
    if (!s_service) return;
    int count = (int)s_service->GetChannels().size();
    if (count == 0) return;
    int prev = s_current_station - 1;
    if (prev < 0) prev = count - 1;
    RadioPlayer_PlayStation(prev);
}

int RadioPlayer_GetState(void) {
    if (!s_service) return RADIO_STATE_STOPPED;
    if (s_service->IsPlaying()) return RADIO_STATE_PLAYING;
    return RADIO_STATE_STOPPED;
}

int RadioPlayer_GetCurrentStation(void) {
    return s_current_station;
}

const char* RadioPlayer_GetStationName(int index) {
    if (!s_service) return "";
    const auto& channels = s_service->GetChannels();
    if (index < 0 || index >= (int)channels.size()) return "";
    strncpy(s_name_buf, channels[index].title.c_str(), sizeof(s_name_buf) - 1);
    s_name_buf[sizeof(s_name_buf) - 1] = '\0';
    return s_name_buf;
}

const char* RadioPlayer_GetStationDesc(int index) {
    if (!s_service) return "";
    const auto& channels = s_service->GetChannels();
    if (index < 0 || index >= (int)channels.size()) return "";
    strncpy(s_desc_buf, channels[index].artist.c_str(), sizeof(s_desc_buf) - 1);
    s_desc_buf[sizeof(s_desc_buf) - 1] = '\0';
    return s_desc_buf;
}

int RadioPlayer_GetStationCount(void) {
    if (!s_service) return 0;
    return (int)s_service->GetChannels().size();
}

void RadioPlayer_SetVolumeGain(float gain) {
    s_volume_gain = gain;
}

float RadioPlayer_GetVolumeGain(void) {
    return s_volume_gain;
}

}  // extern "C"
