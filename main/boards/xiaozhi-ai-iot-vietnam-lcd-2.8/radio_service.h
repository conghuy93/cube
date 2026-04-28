#ifndef RADIO_SERVICE_H
#define RADIO_SERVICE_H

#include <optional>
#include <string>
#include <vector>

class RadioService {
public:
    struct Channel {
        std::string title;
        std::string artist;
        std::string duration;
        std::string url;
    };

    RadioService();
    ~RadioService();

    bool Initialize();

    const std::vector<Channel>& GetChannels() const { return channels_; }
    bool PlayChannelByIndex(size_t index);
    bool PlayChannelByTitle(const std::string& title);
    bool PlayChannelByUrl(const std::string& url, const std::string& display_title = "");
    bool Stop();

    bool IsInitialized() const { return initialized_; }
    bool IsPlaying() const { return is_playing_; }
    std::string ChannelsAsJsonString() const;
    
    // Find similar channels based on title (for suggestions when channel not found)
    std::vector<std::pair<size_t, Channel>> FindSimilarChannels(const std::string& title, size_t max_results = 5) const;
    
    // Save/Load channels from NVS
    bool SetChannels(const std::vector<Channel>& channels);
    bool LoadChannelsFromNvs();

private:
    std::vector<Channel> channels_;
    bool initialized_ = false;
    int current_channel_index_ = -1;
    bool is_playing_ = false;
    std::string current_channel_title_;

    // Debounce Stop() to avoid rapid repeated stop requests
    uint64_t last_stop_time_ms_ = 0;

    bool LoadFromJson(const char* data, size_t length, std::string* error_message = nullptr);
    std::optional<size_t> FindChannelIndexByTitle(const std::string& title) const;
    void ShowPlaybackMessage(const Channel& channel);
    
    // Helper for fuzzy matching
    int CalculateSimilarity(const std::string& str1, const std::string& str2) const;
};

#endif  // RADIO_SERVICE_H
