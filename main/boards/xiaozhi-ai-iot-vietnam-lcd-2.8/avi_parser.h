#ifndef _AVI_PARSER_H_
#define _AVI_PARSER_H_

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <esp_log.h>
#include <esp_heap_caps.h>

enum class AVIChunkType {
    VIDEO,
    AUDIO
};

// Simple AVI container parser for MJPEG+PCM files.
// Each instance owns a FILE* and tracks position independently,
// so video and audio tasks can each have their own parser.
class AVIParser {
public:
    AVIParser(const char* filename, AVIChunkType required_type)
        : required_type_(required_type)
    {
        strncpy(filename_, filename, sizeof(filename_) - 1);
        filename_[sizeof(filename_) - 1] = '\0';
    }

    ~AVIParser() { Close(); }

    AVIParser(const AVIParser&) = delete;
    AVIParser& operator=(const AVIParser&) = delete;

    bool Open() {
        file_ = fopen(filename_, "rb");
        if (!file_) {
            ESP_LOGE(TAG, "Cannot open: %s", filename_);
            return false;
        }

        // RIFF header
        ChunkHeader hdr;
        if (!ReadChunkHeader(&hdr) || strncmp(hdr.id, "RIFF", 4) != 0) {
            ESP_LOGE(TAG, "Not RIFF"); Close(); return false;
        }
        char riff_type[4];
        if (fread(riff_type, 4, 1, file_) != 1 || strncmp(riff_type, "AVI ", 4) != 0) {
            ESP_LOGE(TAG, "Not AVI"); Close(); return false;
        }

        // Find movi LIST, parse headers along the way
        while (!feof(file_) && !ferror(file_)) {
            if (!ReadChunkHeader(&hdr)) break;
            if (strncmp(hdr.id, "LIST", 4) == 0) {
                char list_type[4];
                if (fread(list_type, 4, 1, file_) != 1) break;
                uint32_t list_remaining = hdr.size - 4;

                if (strncmp(list_type, "hdrl", 4) == 0) {
                    ParseHeaderList(list_remaining);
                } else if (strncmp(list_type, "movi", 4) == 0) {
                    movi_pos_ = ftell(file_);
                    movi_len_ = list_remaining;
                    movi_remaining_ = list_remaining;
                    ESP_LOGI(TAG, "movi: pos=%ld len=%u fps=%d audio=%dHz/%dch/%dbit",
                             movi_pos_, movi_len_, fps_,
                             audio_sample_rate_, audio_channels_, audio_bits_per_sample_);
                    break;
                } else {
                    fseek(file_, list_remaining, SEEK_CUR);
                }
            } else {
                fseek(file_, hdr.size, SEEK_CUR);
            }
        }

        if (movi_pos_ == 0) {
            ESP_LOGE(TAG, "No movi list found"); Close(); return false;
        }
        return true;
    }

    void Close() {
        if (file_) { fclose(file_); file_ = nullptr; }
    }

    // Returns size of next matching chunk, 0 if no more.
    // *buffer is caller-allocated (PSRAM), may be reallocated if chunk is larger.
    size_t GetNextChunk(uint8_t** buffer, size_t* buf_capacity) {
        if (!file_ || movi_pos_ == 0) return 0;

        ChunkHeader hdr;
        while (movi_remaining_ > 8) {
            if (!ReadChunkHeader(&hdr)) break;
            movi_remaining_ -= 8;
            if (hdr.size > movi_remaining_) break;

            bool wanted = (required_type_ == AVIChunkType::VIDEO && strncmp(hdr.id, "00dc", 4) == 0) ||
                          (required_type_ == AVIChunkType::AUDIO && strncmp(hdr.id, "01wb", 4) == 0);

            if (wanted && hdr.size > 0) {
                if (hdr.size > *buf_capacity) {
                    uint8_t* nb = (uint8_t*)heap_caps_realloc(*buffer, hdr.size, MALLOC_CAP_SPIRAM);
                    if (!nb) {
                        ESP_LOGE(TAG, "Realloc %u failed", hdr.size);
                        fseek(file_, hdr.size, SEEK_CUR);
                        movi_remaining_ -= hdr.size;
                        SkipPadding(hdr.size);
                        return 0;
                    }
                    *buffer = nb;
                    *buf_capacity = hdr.size;
                }
                if (fread(*buffer, 1, hdr.size, file_) != hdr.size) break;
                movi_remaining_ -= hdr.size;
                SkipPadding(hdr.size);
                return hdr.size;
            }

            // Skip unwanted chunk
            fseek(file_, hdr.size, SEEK_CUR);
            movi_remaining_ -= hdr.size;
            SkipPadding(hdr.size);
        }
        return 0;
    }

    void Rewind() {
        if (file_ && movi_pos_ > 0) {
            fseek(file_, movi_pos_, SEEK_SET);
            movi_remaining_ = movi_len_;
        }
    }

    int GetFps() const { return fps_; }
    int GetAudioSampleRate() const { return audio_sample_rate_; }
    int GetAudioChannels() const { return audio_channels_; }
    int GetAudioBitsPerSample() const { return audio_bits_per_sample_; }
    bool HasAudio() const { return has_audio_; }

private:
    static constexpr const char* TAG = "AVIParser";

    struct ChunkHeader {
        char id[4];
        uint32_t size;
    };

    bool ReadChunkHeader(ChunkHeader* h) {
        return fread(h->id, 4, 1, file_) == 1 && fread(&h->size, 4, 1, file_) == 1;
    }

    void SkipPadding(uint32_t chunk_size) {
        if (chunk_size % 2 && movi_remaining_ > 0) {
            fseek(file_, 1, SEEK_CUR);
            movi_remaining_--;
        }
    }

    void ParseHeaderList(uint32_t remaining) {
        long end_pos = ftell(file_) + remaining;
        int stream_idx = 0;

        while (ftell(file_) < end_pos - 8 && !feof(file_)) {
            ChunkHeader hdr;
            if (!ReadChunkHeader(&hdr)) break;

            if (strncmp(hdr.id, "avih", 4) == 0) {
                if (hdr.size >= 4) {
                    uint32_t us_per_frame = 0;
                    fread(&us_per_frame, 4, 1, file_);
                    if (us_per_frame > 0) fps_ = 1000000 / us_per_frame;
                    if (hdr.size > 4) fseek(file_, hdr.size - 4, SEEK_CUR);
                } else {
                    fseek(file_, hdr.size, SEEK_CUR);
                }
            } else if (strncmp(hdr.id, "LIST", 4) == 0) {
                char lt[4];
                if (fread(lt, 4, 1, file_) != 1) break;
                uint32_t lr = hdr.size - 4;
                if (strncmp(lt, "strl", 4) == 0) {
                    ParseStreamList(lr, stream_idx++);
                } else {
                    fseek(file_, lr, SEEK_CUR);
                }
            } else {
                fseek(file_, hdr.size, SEEK_CUR);
            }
            if (hdr.size % 2 && ftell(file_) < end_pos) fseek(file_, 1, SEEK_CUR);
        }
        fseek(file_, end_pos, SEEK_SET);
    }

    void ParseStreamList(uint32_t remaining, int stream_idx) {
        long end_pos = (long)((uint32_t)ftell(file_) + remaining);
        char stream_type[4] = {};

        while (ftell(file_) < end_pos - 8 && !feof(file_)) {
            ChunkHeader hdr;
            if (!ReadChunkHeader(&hdr)) break;

            if (strncmp(hdr.id, "strh", 4) == 0) {
                if (hdr.size >= 4) {
                    fread(stream_type, 4, 1, file_);
                    ESP_LOGI(TAG, "strl[%d] strh type=%.4s", stream_idx, stream_type);
                    if (hdr.size > 4) fseek(file_, hdr.size - 4, SEEK_CUR);
                } else {
                    fseek(file_, hdr.size, SEEK_CUR);
                }
            } else if (strncmp(hdr.id, "strf", 4) == 0) {
                if (strncmp(stream_type, "auds", 4) == 0) {
                    // Accept WAVEFORMAT (14 bytes) or WAVEFORMATEX (16+ bytes)
                    if (hdr.size >= 14) {
                        long strf_start = ftell(file_);
                        uint16_t fmt_tag = 0, ch = 1, bps = 0, block_align = 0;
                        uint32_t sr = 16000, avg_bps = 0;
                        fread(&fmt_tag,     2, 1, file_);  // +2
                        fread(&ch,          2, 1, file_);  // +4
                        fread(&sr,          4, 1, file_);  // +8
                        fread(&avg_bps,     4, 1, file_);  // +12
                        fread(&block_align, 2, 1, file_);  // +14
                        if (hdr.size >= 16) {
                            fread(&bps,     2, 1, file_);  // +16 (WAVEFORMATEX)
                        } else {
                            // Derive bps from blockAlign / channels
                            bps = (ch > 0) ? (uint16_t)((block_align * 8u) / ch) : 8;
                            if (bps == 0) bps = 8;
                        }
                        audio_channels_ = ch;
                        audio_sample_rate_ = sr;
                        audio_bits_per_sample_ = bps;
                        has_audio_ = true;
                        ESP_LOGI(TAG, "Audio: %dHz %dch %dbit fmt=%d strf=%u",
                                 sr, ch, bps, fmt_tag, hdr.size);
                        // Seek past rest of strf body (handles any extra bytes)
                        fseek(file_, strf_start + (long)hdr.size, SEEK_SET);
                    } else {
                        ESP_LOGW(TAG, "Audio strf too small (%u bytes), skipping", hdr.size);
                        fseek(file_, hdr.size, SEEK_CUR);
                    }
                } else {
                    fseek(file_, hdr.size, SEEK_CUR);
                }
            } else {
                fseek(file_, hdr.size, SEEK_CUR);
            }
            if (hdr.size % 2 && ftell(file_) < end_pos) fseek(file_, 1, SEEK_CUR);
        }
        fseek(file_, end_pos, SEEK_SET);
    }

    char filename_[256];
    AVIChunkType required_type_;
    FILE* file_ = nullptr;
    long movi_pos_ = 0;
    uint32_t movi_len_ = 0;
    uint32_t movi_remaining_ = 0;
    int fps_ = 15;
    int audio_sample_rate_ = 16000;
    int audio_channels_ = 1;
    int audio_bits_per_sample_ = 8;
    bool has_audio_ = false;
};

#endif // _AVI_PARSER_H_
