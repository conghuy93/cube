# 🎬 Stream Mượt Không Lag — Hướng Dẫn Thực Tế

Tài liệu này mô tả các kỹ thuật đã dùng trong `stream_minitv.cc` để đạt stream video+audio mượt trên ESP32-S3, và cách debug khi bị lag.

---

## 1. Kiến Trúc 2 Task Song Song

```
Core 0                        Core 1
──────────────────────        ──────────────────────
AudioTask (priority 5)        VideoTask (priority 3)
  ├─ fetch PCM u8 chunk         ├─ fetch JPEG (frame N+1)
  ├─ u8→int16 convert           ├─ decode JPEG
  ├─ resample nếu cần           ├─ blit to LCD
  ├─ OutputData → codec         └─ chờ audio_time_ms_ ≥ deadline
  └─ cập nhật audio_time_ms_
```

Audio chạy Core 0, Video chạy Core 1. Hai task **không tranh nhau CPU** → video không giật do audio bận.

---

## 2. Double-Buffer Ping-Pong (Zero Display Stall)

```
Vòng lặp video:
  Bước 1: draw_frame(decoded[cur])        ← hiển thị frame N (đã decode sẵn)
  Bước 2: fetch_decode(N+1, decoded[nxt]) ← decode frame N+1 song song khi chờ sync
  Bước 3: chờ audio_time_ms_ ≥ deadline
  Bước 4: cur = nxt  (swap buffer)
```

Hai buffers `decoded[0]` và `decoded[1]` trong PSRAM (240×240×2 = ~115KB mỗi cái).  
Kết quả: **không bao giờ đợi decode** trước khi vẽ — decode đã xong trong lúc chờ sync.

### Quan Trọng
Nếu bỏ ping-pong (chỉ 1 buffer), thời gian hiển thị = decode + transfer ≈ 30–50ms → drop frames ở 15fps.

---

## 3. Persistent HTTP Connection (Tái Dùng TCP)

```cpp
// 1 client dùng cho toàn bộ session video
http_cfg.keep_alive_enable = true;
esp_http_client_handle_t http_client = esp_http_client_init(&http_cfg);

// Mỗi frame chỉ đổi URL, không reconnect
esp_http_client_set_url(http_client, url);
esp_http_client_open(http_client, 0);
```

Mỗi TCP handshake tốn ~20–80ms trên WiFi. Với 15fps, nếu reconnect mỗi frame → **mất 300–1200ms/giây** chỉ vào handshake.

### Khi Connection Bị Đứt
```cpp
// Tự động reconnect 1 lần
esp_http_client_cleanup(http_client);
http_client = esp_http_client_init(&http_cfg);
esp_http_client_open(http_client, url);
```

---

## 4. Đồng Bộ Audio-Video (Interpolation)

Video task không chỉ đọc `audio_time_ms_` thô — nó **nội suy** bằng wall clock:

```cpp
int64_t a_base  = audio_time_ms_;        // lần cuối audio task cập nhật
int64_t a_wall  = audio_update_wall_ms_; // timestamp của lần cập nhật đó
int64_t elapsed = esp_timer_get_time()/1000 - a_wall;
int64_t estimated_now = a_base + elapsed; // ước lượng thời gian audio hiện tại
```

Tại sao cần? Audio task cập nhật `audio_time_ms_` theo từng **chunk 8KB (~0.5s)**. Nếu dùng giá trị thô, video sẽ "đứng" 0.5s rồi nhảy vọt → giật hình rõ ràng.

---

## 5. DMA Transfer 20 Dòng/Lần

```cpp
const int DMA_LINE_ROWS = 20;
uint16_t* dma_buf = heap_caps_malloc(
    display_width_ * DMA_LINE_ROWS * sizeof(uint16_t),
    MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);  // ← PHẢI ở internal RAM
```

Mỗi frame 240×240 → 12 lần DMA (240/20). Nếu dùng 4 dòng mặc định → 60 lần DMA — thêm overhead.

| Rows/call | DMA calls/frame | Overhead |
|---|---|---|
| 4 (default) | 60 | cao |
| 20 | 12 | **tốt** |
| 240 | 1 | cần 115KB internal RAM — không đủ |

### Rule: DMA Buffer PHẢI ở Internal RAM
`MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL` — PSRAM không hỗ trợ DMA trực tiếp.

---

## 6. Memory Layout

| Buffer | Kích thước | Vị trí | Lý do |
|---|---|---|---|
| `frame_buf` (JPEG raw) | 64KB | PSRAM | Chỉ cần đọc tuần tự |
| `decoded[0]`, `decoded[1]` | ~115KB × 2 | PSRAM | Lớn, không cần tốc độ cao |
| `dma_buf` | display_w × 20 × 2 ≈ 9.6KB | Internal DMA | SPI DMA yêu cầu |
| `audio_buf` | 8KB | PSRAM | Đủ |
| Task stack video | 10KB | PSRAM | Tiết kiệm internal RAM |
| Task stack audio | 12KB | PSRAM | Tiết kiệm internal RAM |
| Task TCB | ~200B × 2 | Internal | FreeRTOS yêu cầu |

---

## 7. Nguyên Nhân Lag & Cách Fix

### 7.1 Frame Drop (Hình Giật, Bỏ Frame)

**Triệu chứng**: `actual_fps` thấp hơn `1000/frame_ms` trong log  
**Nguyên nhân thường gặp**:

| Nguyên nhân | Dấu hiệu log | Fix |
|---|---|---|
| Server chậm trả frame | HTTP timeout hoặc `fetch > frame_ms` | Tăng server FPS buffer, giảm JPEG quality |
| WiFi yếu | Nhiều retry, RSSI < -75dBm | Đặt server gần hơn, dùng 2.4GHz |
| PSRAM contention | Lag đều | Giảm DMA rows, kiểm tra task priority |

### 7.2 Audio-Video Lệch Nhau

**Triệu chứng**: Tiếng và hình không khớp  
**Debug**:
```
// Thêm log trong VideoTask:
ESP_LOGD(TAG, "frame=%d target_ms=%lld audio_est=%lld diff=%lld",
         frame_count, frame_target_ms, a_base + elapsed,
         (a_base + elapsed) - frame_target_ms);
```
- `diff` > 200ms → audio chậm hơn video: giảm `AUDIO_CHUNK_BYTES` để update `audio_time_ms_` thường hơn
- `diff` < -200ms → video chạy trước audio: server audio lag

### 7.3 Audio Bị Vỡ / Crackle

**Nguyên nhân**: Resample ratio quá cao hoặc `complexity` quá thấp  
**Fix**:
```cpp
cfg.complexity = 4;  // tăng từ 2 lên 4 — chậm hơn nhưng chất lượng cao hơn
cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_QUALITY;
```

### 7.4 Memory Allocation Fail Lúc Play

**Triệu chứng**: `"Failed to allocate video buffers"` trong log  
**Fix**: Gọi `Stop()` đúng cách trước khi `Play()` lại. Kiểm tra PSRAM available:
```cpp
ESP_LOGI(TAG, "PSRAM free: %d", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
```
Cần ít nhất **350KB PSRAM free** cho 2 decoded buffers + frame_buf.

---

## 8. Checklist Trước Khi Stream

- [ ] Server trả frame đúng kích thước `240×240` JPEG
- [ ] `frame_count` và `duration_ms` trong `/channel_info` chính xác
- [ ] WiFi RSSI ≥ -65dBm (`iw dev wlan0 station dump` trên PC)
- [ ] PSRAM free ≥ 350KB (`heap_caps_get_free_size(MALLOC_CAP_SPIRAM)`)
- [ ] Audio task priority (5) cao hơn Video task priority (3)
- [ ] `AUDIO_CHUNK_BYTES = 8192` (~0.5s) — không tăng lên vì làm sync kém hơn

---

## 📁 File Tham Chiếu

[main/boards/xingzhi-cube-1.54tft-wifi/stream_minitv.cc](../main/boards/xingzhi-cube-1.54tft-wifi/stream_minitv.cc)  
[main/boards/xingzhi-cube-1.54tft-wifi/stream_minitv.h](../main/boards/xingzhi-cube-1.54tft-wifi/stream_minitv.h)
