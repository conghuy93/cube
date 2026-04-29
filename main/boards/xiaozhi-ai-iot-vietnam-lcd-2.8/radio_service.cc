#include "sdkconfig.h"

#include "radio_service.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>

#include "application.h"
#include "board.h"
#include "display/display.h"
#include "stream_player_c.h"
#include "radio_channels.inc"
#include "settings.h"

namespace {

constexpr const char* TAG = "RadioService";

std::string Trim(const std::string& value) {
    auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return "";
    }
    auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

std::string ToLower(const std::string& value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return result;
}

}  // namespace

RadioService::RadioService() = default;
RadioService::~RadioService() = default;

bool RadioService::Initialize() {
    channels_.clear();
    initialized_ = false;
    current_channel_index_ = -1;
    is_playing_ = false;
    current_channel_title_.clear();

    // Try to load from NVS first
    if (LoadChannelsFromNvs()) {
        ESP_LOGI(TAG, "Loaded %u radio channel(s) from NVS", static_cast<unsigned>(channels_.size()));
        initialized_ = true;
        return true;
    }

    // Fallback to default channels
    const char* json_data = radio_config::kDefaultRadioChannelsJson;
    size_t json_length = strlen(json_data);

    std::string error_message;
    if (!LoadFromJson(json_data, json_length, &error_message)) {
        ESP_LOGE(TAG, "Failed to load radio channels: %s", error_message.c_str());
        return false;
    }

    if (channels_.empty()) {
        ESP_LOGW(TAG, "Radio channel list is empty");
    }

    initialized_ = true;
    ESP_LOGI(TAG, "Loaded %u radio channel(s) from default config", static_cast<unsigned>(channels_.size()));
    return true;
}

bool RadioService::PlayChannelByIndex(size_t index) {
    if (!initialized_) {
        ESP_LOGW(TAG, "Radio service not initialized");
        return false;
    }
    if (index >= channels_.size()) {
        ESP_LOGW(TAG, "Channel index %u out of range", static_cast<unsigned>(index));
        return false;
    }

    const auto& channel = channels_[index];
    ShowPlaybackMessage(channel);

    if (!StreamPlayer_PlayDirectUrl(channel.url.c_str())) {
        ESP_LOGE(TAG, "Failed to start streaming channel: %s", channel.url.c_str());
        return false;
    }

    current_channel_index_ = static_cast<int>(index);
    current_channel_title_ = channel.title;
    is_playing_ = true;
    ESP_LOGI(TAG, "Playing channel #%u: %s", static_cast<unsigned>(index), channel.title.c_str());
    return true;
}

bool RadioService::PlayChannelByTitle(const std::string& title) {
    if (!initialized_) {
        ESP_LOGW(TAG, "Radio service not initialized");
        return false;
    }

    if (title.empty()) {
        ESP_LOGW(TAG, "Empty channel title provided");
        return false;
    }

    auto index = FindChannelIndexByTitle(title);
    if (!index.has_value()) {
        ESP_LOGW(TAG, "Channel not found: %s", title.c_str());
        return false;
    }
    return PlayChannelByIndex(index.value());
}

bool RadioService::PlayChannelByUrl(const std::string& url, const std::string& display_title) {
    if (url.empty()) {
        ESP_LOGW(TAG, "Empty URL provided for direct radio playback");
        return false;
    }

    Channel temp_channel;
    temp_channel.url = url;
    temp_channel.title = display_title.empty() ? url : display_title;
    temp_channel.artist = "";
    temp_channel.duration = "N/A";

    ShowPlaybackMessage(temp_channel);

    if (!StreamPlayer_PlayDirectUrl(url.c_str())) {
        ESP_LOGE(TAG, "Failed to stream radio URL: %s", url.c_str());
        return false;
    }

    current_channel_index_ = -1;
    current_channel_title_ = temp_channel.title.empty() ? temp_channel.url : temp_channel.title;
    is_playing_ = true;
    ESP_LOGI(TAG, "Playing custom radio URL: %s", url.c_str());
    return true;
}

bool RadioService::Stop() {
    if (!is_playing_) {
        return false;
    }

    // Debounce: ignore repeated Stop() calls within 100ms
    uint64_t current_time = esp_timer_get_time() / 1000; // ms
    if (last_stop_time_ms_ > 0 && (current_time - last_stop_time_ms_) < 100) {
        ESP_LOGD(TAG, "RadioService::Stop() debounced - too soon after last stop");
        return false;
    }
    last_stop_time_ms_ = current_time;

    StreamPlayer_Stop();

    is_playing_ = false;
    current_channel_index_ = -1;
    current_channel_title_.clear();
    last_stop_time_ms_ = 0;

    auto& app = Application::GetInstance();
    app.Schedule([]() {
        auto display = Board::GetInstance().GetDisplay();
        if (display) {
            display->SetChatMessage("system", "\xf0\x9f\x93\xbb \xc4\x90\xc3\xa3 d\xe1\xbb\xabng ph\xc3\xa1t radio");
        }
        
        std::string payload = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/radio_stopped\",\"params\":{}}";
        Application::GetInstance().SendMcpMessage(payload);
        ESP_LOGI("RadioService", "Sent MCP notification: radio_stopped to server");
        
        ESP_LOGI("RadioService", "[Radio] Stop completed - state transition handled by caller");
    });
    ESP_LOGI(TAG, "Radio playback stopped");
    return true;
}

std::string RadioService::ChannelsAsJsonString() const {
    cJSON* array = cJSON_CreateArray();
    for (size_t i = 0; i < channels_.size(); ++i) {
        const auto& channel = channels_[i];
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "index", static_cast<int>(i));
        cJSON_AddStringToObject(item, "title", channel.title.c_str());
        cJSON_AddStringToObject(item, "artist", channel.artist.c_str());
        cJSON_AddStringToObject(item, "duration", channel.duration.c_str());
        cJSON_AddStringToObject(item, "url", channel.url.c_str());
        cJSON_AddItemToArray(array, item);
    }

    char* printed = cJSON_PrintUnformatted(array);
    std::string result = printed ? printed : "[]";
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(array);
    return result;
}

bool RadioService::LoadFromJson(const char* data, size_t length, std::string* error_message) {
    if (data == nullptr || length == 0) {
        if (error_message) {
            *error_message = "radio channel JSON is empty";
        }
        return false;
    }

    cJSON* root = cJSON_ParseWithLength(data, length);
    if (root == nullptr) {
        if (error_message) {
            *error_message = "radio channel JSON is invalid";
        }
        return false;
    }

    if (!cJSON_IsArray(root)) {
        if (error_message) {
            *error_message = "radio channel JSON must be an array";
        }
        cJSON_Delete(root);
        return false;
    }

    size_t index = 0;
    channels_.clear();
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        if (!cJSON_IsObject(item)) {
            ESP_LOGW(TAG, "Skipping non-object entry at index %u", static_cast<unsigned>(index++));
            continue;
        }

        cJSON* title = cJSON_GetObjectItem(item, "title");
        cJSON* artist = cJSON_GetObjectItem(item, "artist");
        cJSON* duration = cJSON_GetObjectItem(item, "duration");
        cJSON* url = cJSON_GetObjectItem(item, "url");

        if (!cJSON_IsString(title) || !cJSON_IsString(url)) {
            ESP_LOGW(TAG, "Skipping entry missing title or url at index %u", static_cast<unsigned>(index++));
            continue;
        }

        Channel channel{};
        channel.title = Trim(title->valuestring);
        channel.artist = cJSON_IsString(artist) ? Trim(artist->valuestring) : "";
        channel.duration = cJSON_IsString(duration) ? Trim(duration->valuestring) : "N/A";
        channel.url = Trim(url->valuestring);

        if (channel.title.empty() || channel.url.empty()) {
            ESP_LOGW(TAG, "Skipping entry with empty title/url at index %u", static_cast<unsigned>(index++));
            continue;
        }

        channels_.push_back(std::move(channel));
        ++index;
    }

    cJSON_Delete(root);
    return true;
}

std::optional<size_t> RadioService::FindChannelIndexByTitle(const std::string& title) const {
    auto normalized = ToLower(Trim(title));
    if (normalized.empty()) {
        return std::nullopt;
    }

    // First try exact match
    for (size_t i = 0; i < channels_.size(); ++i) {
        if (ToLower(channels_[i].title) == normalized) {
            return i;
        }
    }

    // Try partial match (e.g., "VOV1" matches "VOV1 - Thời sự")
    for (size_t i = 0; i < channels_.size(); ++i) {
        auto channel_title_lower = ToLower(channels_[i].title);
        if (channel_title_lower.find(normalized) != std::string::npos ||
            normalized.find(channel_title_lower) != std::string::npos) {
            return i;
        }
    }

    // Try matching by extracting key words
    std::string key_part;
    std::string number_part;
    for (char c : normalized) {
        if (std::isalnum(c)) {
            if (std::isdigit(c)) {
                number_part += c;
            } else {
                key_part += c;
            }
        }
    }

    if (!key_part.empty()) {
        for (size_t i = 0; i < channels_.size(); ++i) {
            auto channel_title_lower = ToLower(channels_[i].title);
            if (channel_title_lower.find(key_part) != std::string::npos) {
                if (number_part.empty() || channel_title_lower.find(number_part) != std::string::npos) {
                    return i;
                }
            }
        }
    }

    return std::nullopt;
}

int RadioService::CalculateSimilarity(const std::string& str1, const std::string& str2) const {
    auto s1 = ToLower(str1);
    auto s2 = ToLower(str2);
    
    if (s1 == s2) {
        return 100;
    }
    
    if (s1.find(s2) != std::string::npos || s2.find(s1) != std::string::npos) {
        return 80;
    }
    
    int common = 0;
    size_t min_len = std::min(s1.length(), s2.length());
    for (size_t i = 0; i < min_len; ++i) {
        if (s1[i] == s2[i]) {
            common++;
        }
    }
    
    int max_common_substring = 0;
    for (size_t i = 0; i < s1.length(); ++i) {
        for (size_t j = 0; j < s2.length(); ++j) {
            int len = 0;
            while (i + len < s1.length() && j + len < s2.length() && s1[i + len] == s2[j + len]) {
                len++;
            }
            if (len > max_common_substring) {
                max_common_substring = len;
            }
        }
    }
    
    int score = 0;
    if (min_len > 0) {
        score += (common * 30) / min_len;
    }
    if (std::max(s1.length(), s2.length()) > 0) {
        score += (max_common_substring * 50) / std::max(s1.length(), s2.length());
    }
    
    return score;
}

std::vector<std::pair<size_t, RadioService::Channel>> RadioService::FindSimilarChannels(const std::string& title, size_t max_results) const {
    std::vector<std::pair<size_t, Channel>> results;
    if (title.empty() || channels_.empty()) {
        return results;
    }

    std::vector<std::pair<size_t, int>> scored_channels;
    for (size_t i = 0; i < channels_.size(); ++i) {
        int score = CalculateSimilarity(title, channels_[i].title);
        if (score > 0) {
            scored_channels.push_back({i, score});
        }
    }

    std::sort(scored_channels.begin(), scored_channels.end(),
        [](const std::pair<size_t, int>& a, const std::pair<size_t, int>& b) {
            return a.second > b.second;
        });

    for (size_t i = 0; i < std::min(max_results, scored_channels.size()); ++i) {
        results.push_back({scored_channels[i].first, channels_[scored_channels[i].first]});
    }

    return results;
}

void RadioService::ShowPlaybackMessage(const Channel& channel) {
    auto message_title = channel.title.empty() ? channel.url : channel.title;
    auto artist_line = channel.artist.empty() ? std::string("VOV") : channel.artist;

    auto& app = Application::GetInstance();
    app.Schedule([message_title, artist_line]() {
        auto display = Board::GetInstance().GetDisplay();
        if (display) {
            std::string body = "\xf0\x9f\x93\xbb \xc4\x90\x61ng ph\xc3\xa1t Radio\n" + message_title;
            if (!artist_line.empty()) {
                body += "\n" + artist_line;
            }
            display->SetChatMessage("system", body.c_str());
        }
    });
}

bool RadioService::SetChannels(const std::vector<Channel>& channels) {
    channels_ = channels;
    
    Settings settings("radio", true);
    
    // Clear old channels
    for (int i = 0; i < 100; i++) {
        char key[16];
        snprintf(key, sizeof(key), "ch_%d", i);
        settings.EraseKey(key);
    }
    
    settings.SetInt("count", static_cast<int32_t>(channels_.size()));
    
    for (size_t i = 0; i < channels_.size(); i++) {
        char key[16];
        snprintf(key, sizeof(key), "ch_%d", static_cast<int>(i));
        
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "title", channels_[i].title.c_str());
        cJSON_AddStringToObject(item, "artist", channels_[i].artist.c_str());
        cJSON_AddStringToObject(item, "duration", channels_[i].duration.c_str());
        cJSON_AddStringToObject(item, "url", channels_[i].url.c_str());
        
        char* printed = cJSON_PrintUnformatted(item);
        if (printed) {
            settings.SetString(key, printed);
            cJSON_free(printed);
        }
        cJSON_Delete(item);
    }
    
    ESP_LOGI(TAG, "Saved %u radio channel(s) to NVS", static_cast<unsigned>(channels_.size()));
    return true;
}

bool RadioService::LoadChannelsFromNvs() {
    Settings settings("radio", false);
    
    int32_t count = settings.GetInt("count", -1);
    if (count <= 0 || count > 100) {
        ESP_LOGD(TAG, "No radio channels found in NVS, using defaults");
        return false;
    }
    
    channels_.clear();
    
    for (int32_t i = 0; i < count; i++) {
        char key[16];
        snprintf(key, sizeof(key), "ch_%d", static_cast<int>(i));
        std::string json_str = settings.GetString(key, "");
        
        if (json_str.empty()) {
            ESP_LOGW(TAG, "Channel %d missing, skipping", i);
            continue;
        }
        
        cJSON* item = cJSON_Parse(json_str.c_str());
        if (!item || !cJSON_IsObject(item)) {
            ESP_LOGW(TAG, "Invalid channel %d JSON, skipping", i);
            if (item) cJSON_Delete(item);
            continue;
        }
        
        cJSON* title = cJSON_GetObjectItem(item, "title");
        cJSON* url = cJSON_GetObjectItem(item, "url");
        
        if (!cJSON_IsString(title) || !cJSON_IsString(url)) {
            ESP_LOGW(TAG, "Channel %d missing title/url, skipping", i);
            cJSON_Delete(item);
            continue;
        }
        
        Channel channel;
        channel.title = Trim(title->valuestring);
        channel.url = Trim(url->valuestring);
        
        cJSON* artist = cJSON_GetObjectItem(item, "artist");
        channel.artist = cJSON_IsString(artist) ? Trim(artist->valuestring) : "";
        
        cJSON* duration = cJSON_GetObjectItem(item, "duration");
        channel.duration = cJSON_IsString(duration) ? Trim(duration->valuestring) : "N/A";
        
        if (!channel.title.empty() && !channel.url.empty()) {
            channels_.push_back(channel);
        }
        
        cJSON_Delete(item);
    }
    
    if (channels_.empty()) {
        ESP_LOGD(TAG, "No valid radio channels loaded from NVS, using defaults");
        return false;
    }
    
    return true;
}
