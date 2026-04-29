# Stream Server — Kỹ thuật đảm bảo hình nét, không lag, không xé hình

> Tài liệu này ghi lại **toàn bộ kỹ thuật đã được triển khai thành công** trên hệ thống  
> Server: `scripts/video-server/` (Python/Flask)  
> Firmware: `main/boards/.../stream_minitv.cc` (ESP32-S3, ESP-IDF 5.x)

---

## Tổng quan kiến trúc

```
┌──────────────────────────────────────────────────────────────────┐
│                    PC / Video Server (Python)                    │
│                                                                  │
│  ┌─────────────────┐  ┌─────────────────┐  ┌─────────────────┐  │
│  │  video_processor│  │  screen_capture │  │ external_stream │  │
│  │  (MP4 offline)  │  │  (Desktop live) │  │ (YouTube live)  │  │
│  └────────┬────────┘  └────────┬────────┘  └────────┬────────┘  │
│           │                   │                     │           │
│           └───────────────────┴─────────────────────┘           │
│                               │                                  │
│                        Flask HTTP Server                         │
│                  /channel_info  /frame/<ch>/<ms>                 │
│                  /audio/<ch>/<start>/<len>                       │
└───────────────────────────────┬──────────────────────────────────┘
                                │ WiFi HTTP (keep-alive TCP)
┌───────────────────────────────▼──────────────────────────────────┐
│                    ESP32-S3 Firmware                             │
│                                                                  │
│  VideoTask (PSRAM stack 10KB)   AudioTask (PSRAM stack 12KB)     │
│   ping-pong decode buffer        PCM u8 → AudioCodec I2S        │
│   persistent HTTP client         audio_time_ms_ + interpolation │
│   DMA_LINE_ROWS=20 → LCD SPI                                     │
└──────────────────────────────────────────────────────────────────┘
```

---

## Phần 1 — Server: xử lý hình ảnh

### 1.1 Resize với INTER_LANCZOS4

**File:** `screen_capture.py` — `_resize_crop()`, `_resize_letterbox()`

```python
resized = cv2.resize(cropped, (tw, th), interpolation=cv2.INTER_LANCZOS4)
```

`INTER_LANCZOS4` là thuật toán nội suy bậc 4 — sắc nét hơn `INTER_LINEAR` và `INTER_AREA` khi scale từ màn hình lớn (1920×1080) xuống 240×240. Chi phí CPU cao hơn nhưng chấp nhận được ở 15fps.

**Chế độ resize:**

| Chế độ | Cách hoạt động | Kết quả |
|--------|---------------|---------|
| `crop` | Cắt hình vuông từ tâm → scale | Không viền đen, tối đa chi tiết (mất 2 cạnh) |
| `letterbox` | Scale toàn bộ vào 240×240 | Giữ tỉ lệ, có viền đen 2 bên |

**Mặc định:** `crop_mode='crop'` — phù hợp màn hình desktop 16:9.

---

### 1.2 Sharpen kernel (làm nét sau resize)

**File:** `screen_capture.py`, `external_stream.py` — `_apply_sharpen()`

```python
@staticmethod
def _apply_sharpen(frame, level):
    """Sharpen: 0=off  1=soft  2=medium  3=strong."""
    if level == 0:
        return frame
    center = [0, 5, 6, 9][level]
    side   = [0, -1, -1, -2][level]
    kernel = np.array([[0,    side,   0   ],
                       [side, center, side ],
                       [0,    side,   0   ]], dtype=np.float32)
    return cv2.filter2D(frame, -1, kernel)
```

Kernel này là **unsharp mask xấp xỉ** — tăng cường biên (edge enhancement) sau khi resize làm mờ nhẹ. Giá trị `center` và `side` theo bảng:

| Level | center | side | Hiệu ứng |
|-------|--------|------|----------|
| 0 | — | — | Tắt |
| 1 | 5 | -1  | Nhẹ (4 lân cận × -1 + center×5 → sum=1) |
| 2 | 6 | -1  | Trung bình (sum=2, tăng độ sáng nhẹ) |
| 3 | 9 | -2  | Mạnh (sum=1 nhưng biên rất nổi bật) |

**Mặc định:** `sharpen=2` — đủ nét trên màn hình 1.54" TFT.

---

### 1.3 JPEG encode — quality vs. size vs. tốc độ decode

**Video offline** (`video_processor.py`):
```python
cv2.imencode(".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), 50])
```
Quality 50 — offline pre-encode, không thể thay đổi runtime. File nhỏ (~3–5KB/frame).

**Screen capture** (`screen_capture.py`) và **External stream** (`external_stream.py`):
```python
cv2.imencode(".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
```
Quality mặc định **90**, có thể thay đổi runtime qua Web UI hoặc API:
```bash
curl -X POST http://<IP>:8001/screen/config -d '{"jpeg_quality": 77}'
```

**Bảng tham chiếu chọn quality:**

| Quality | Size/frame | ESP32 decode | Dùng khi |
|---------|-----------|--------------|----------|
| 50–60 | 3–5 KB | ~15ms | Mạng chậm, CPU cần nhẹ |
| 75–80 | 6–9 KB | ~20ms | **Cân bằng tốt nhất** |
| 85–90 | 10–15 KB | ~30ms | WiFi tốt, muốn nét tối đa |
| > 90 | >15 KB | ~40ms+ | Dễ drop frame, không khuyến nghị |

**Lý do không dùng quality > 90:** ESP32 fetch 15+ KB qua WiFi mất ~25ms + decode 40ms = 65ms/frame → vượt quá 67ms budget của 15fps → drop frame → xé hình.

---

### 1.4 FPS pacing chính xác

**File:** `screen_capture.py`, `external_stream.py`

```python
t0 = time.monotonic()
# ... capture + resize + encode ...
elapsed  = time.monotonic() - t0
interval = 1.0 / fps
if elapsed < interval:
    time.sleep(interval - elapsed)
```

FPS pacing bù đắp thời gian xử lý — nếu encode mất 30ms và interval=67ms thì sleep 37ms. Đảm bảo server publish frame đều đặn, không bị burst.

Config đọc mỗi frame:
```python
with self._config_lock:
    fps     = self._fps
    quality = self._jpeg_quality
    # ...
```
→ Thay đổi FPS/quality qua Web UI có hiệu lực **ngay frame tiếp theo**, không cần restart.

---

### 1.5 External stream — 1 ffmpeg process đồng bộ A/V

**File:** `external_stream.py`

**Vấn đề:** YouTube tách video và audio thành 2 CDN URL riêng. Nếu tải song song từ 2 process/thread, lệch phase A/V là không thể tránh do CDN latency khác nhau.

**Giải pháp:** 1 ffmpeg process xử lý cả video lẫn audio, tự căn PTS nội bộ:

```python
cmd = (
    ["ffmpeg", "-loglevel", "error"]
    + rc + ["-i", video_url] + rc + ["-i", audio_url]
    + [
        # Video → rawvideo BGR → stdout
        "-map", "0:v",
        "-vf", f"crop=ih:ih:(iw-ih)/2:0,scale={w}:{h}",
        "-r", str(fps),
        "-f", "rawvideo", "-pix_fmt", "bgr24", "pipe:1",
        # Audio → PCM u8 → TCP socket localhost
        "-map", "1:a",
        "-acodec", "pcm_u8",
        "-ar", str(self.sample_rate), "-ac", "1",
        "-f", "u8", f"tcp://127.0.0.1:{audio_port}",
    ]
)
```

ffmpeg tự đồng bộ PTS giữa `0:v` và `1:a` → A/V luôn khớp dù 2 CDN URL khác nhau.

**Vòng lặp đọc video (BGR raw → sharpen → JPEG):**
```python
raw   = self._v_proc.stdout.read(frame_bytes)    # w*h*3 bytes
frame = np.frombuffer(raw, dtype=np.uint8).reshape((h, w, 3))
frame = self._apply_sharpen(frame, sharpen)
_, buf = cv2.imencode(".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
```
ffmpeg đã crop/scale → Python chỉ sharpen + encode → tốc độ cao.

---

### 1.6 Audio epoch — chống lệch A/V khi re-enter

**File:** `external_stream.py` — `sync()`, `get_audio()`

```python
def sync(self):
    """Gọi khi ESP32 query /channel_info trước Play.
    Đặt epoch = vị trí audio hiện tại → pos=0 của ESP32 khớp với live edge.
    """
    with self._audio_lock:
        self._audio_epoch = self._audio_written

def get_audio(self, start: int, length: int) -> bytes:
    # Auto-resync: khi start==0, audio đã chảy → nhảy epoch đến live edge
    if start == 0 and self._audio_epoch == 0 and self._audio_written > length:
        self._audio_epoch = max(0, self._audio_written - length)
    actual_start = start + self._audio_epoch
    # ... slice ring buffer ...
```

Kỹ thuật này đảm bảo:
- Khi người dùng vào xem ở giữa stream → audio không phát từ đầu
- Khi thoát ra rồi vào lại → `sync()` được gọi qua `/channel_info`, audio bắt đầu đúng vị trí live

---

## Phần 2 — Firmware: hiển thị không xé hình

### 2.1 Double-decode ping-pong buffer

**File:** `stream_minitv.cc` — `VideoTask`

```cpp
uint16_t* decoded[2] = {
    (uint16_t*)heap_caps_aligned_alloc(16, out_bytes, MALLOC_CAP_SPIRAM),
    (uint16_t*)heap_caps_aligned_alloc(16, out_bytes, MALLOC_CAP_SPIRAM),
};
```

Trong vòng lặp:
```
Step 1: draw_frame(decoded[cur])          // hiển thị frame N
Step 2: fetch_decode(next_frame, decoded[nxt])  // tải + decode frame N+1 song song
Step 3: wait đến đúng thời điểm hiển thị
Step 4: cur = nxt  → quay lại Step 1
```

**Tác dụng:** Trong khi ESP32 flush frame N ra LCD (mất ~20ms), frame N+1 đang được tải và decode. Không có khoảng trống hiển thị → không lag.

Cấp phát **aligned 16 bytes** trong PSRAM để DMA controller truy cập hiệu quả.

---

### 2.2 DMA_LINE_ROWS = 20 — giảm số SPI transaction

**File:** `stream_minitv.cc` — `VideoTask`

```cpp
const int DMA_LINE_ROWS = 20;
uint16_t* dma_buf = (uint16_t*)heap_caps_malloc(
    self->display_width_ * DMA_LINE_ROWS * sizeof(uint16_t),
    MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

// Blit từng dải 20 dòng
for (int y = 0; y < draw_h; y += DMA_LINE_ROWS) {
    int h = std::min(DMA_LINE_ROWS, draw_h - y);
    memcpy(dma_buf, src + y * img_w, draw_w * h * sizeof(uint16_t));
    esp_lcd_panel_draw_bitmap(panel_, x0, y0+y, x0+draw_w, y0+y+h, dma_buf);
}
```

| DMA_LINE_ROWS | Số transaction SPI | Thời gian flush 240×240 |
|---------------|-------------------|------------------------|
| 4 (default) | 60 | ~30ms |
| 20 (hiện tại) | 12 | ~12ms |
| 40 | 6 | ~7ms |

`dma_buf` cấp phát trong **internal SRAM** (`MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL`) vì DMA không truy cập được PSRAM trực tiếp.

---

### 2.3 Persistent HTTP client — tái dùng TCP connection

**File:** `stream_minitv.cc`

```cpp
esp_http_client_config_t http_cfg = {};
http_cfg.keep_alive_enable = true;
http_cfg.buffer_size       = 8192;
esp_http_client_handle_t http_client = esp_http_client_init(&http_cfg);

// Mỗi frame: chỉ thay URL, không init lại client
esp_http_client_set_url(http_client, url);
err = esp_http_client_open(http_client, 0);
// Nếu connection dropped → tự recreate và retry 1 lần
if (err != ESP_OK) {
    esp_http_client_cleanup(http_client);
    http_client = esp_http_client_init(&http_cfg);
    // ...retry...
}
```

**Tác dụng:** TCP 3-way handshake (~5–10ms) chỉ xảy ra 1 lần khi bắt đầu. Mỗi frame sau đó chỉ mất thời gian HTTP request (~2–5ms) + download JPEG.

---

### 2.4 Audio interpolation — sync mượt không giật

**File:** `stream_minitv.cc`

```cpp
// AudioTask cập nhật 2 biến atomic sau mỗi chunk
self->audio_time_ms_       = byte_pos * 1000 / 16000;  // position PCM
self->audio_update_wall_ms_ = esp_timer_get_time() / 1000;  // wall clock lúc update

// VideoTask sync-wait dùng interpolation
int64_t a_base  = self->audio_time_ms_;
int64_t a_wall  = self->audio_update_wall_ms_;
int64_t elapsed = (a_wall > 0) ? (esp_timer_get_time() / 1000 - a_wall) : 0;
if (a_base + elapsed >= frame_target_ms) break;
vTaskDelay(pdMS_TO_TICKS(2));
```

**Vấn đề giải quyết:** `audio_time_ms_` cập nhật theo từng chunk 8KB (~0.5s). Nếu VideoTask chờ nguyên chunk → video giật 0.5s mỗi sync. Interpolation cộng `elapsed` kể từ lần update cuối → sync mượt ở độ phân giải 2ms.

---

### 2.5 Pre-fetch frame đầu tiên trước vòng lặp

**File:** `stream_minitv.cc`

```cpp
// Fetch frame 1 trước khi vào vòng lặp
int cur = 0;
FrameInfo cur_info = fetch_decode(frame_count, decoded[cur]);

while (!self->stop_requested_) {
    draw_frame(decoded[cur], cur_info.w, cur_info.h);  // hiển thị ngay
    // ...fetch next...
}
```

**Tác dụng:** Tránh hiển thị màn hình đen 1–2 giây khi stream bắt đầu. Frame đầu tiên sẵn sàng trước khi vòng lặp chạy.

---

### 2.6 Phân bổ RAM đúng loại

| Buffer | Vị trí | Lý do |
|--------|--------|-------|
| `frame_buf` (64KB, JPEG raw) | PSRAM | Lớn, không cần tốc độ cao |
| `decoded[0]`, `decoded[1]` (115KB mỗi cái, RGB565) | PSRAM | Rất lớn, chỉ đọc/ghi tuần tự |
| `dma_buf` (9.6KB, 20 dòng × 240 × 2B) | Internal SRAM | DMA không dùng được PSRAM |
| VideoTask stack (10KB) | PSRAM | Stack video thuần — không gọi SPI flash |
| AudioTask stack (12KB) | PSRAM | Stack audio thuần — không gọi SPI flash |

> **Quy tắc quan trọng:** Task nào gọi NVS/SPI flash phải dùng **Internal SRAM** stack (`MALLOC_CAP_INTERNAL`). Task gọi NVS từ PSRAM stack sẽ crash: `assert failed: esp_task_stack_is_sane_cache_disabled()`.

---

## Phần 3 — Tổng kết: chuỗi kỹ thuật từ server đến màn hình

```
Màn hình Desktop (1920×1080)
  │
  ▼ mss.grab() → BGRA
  │
  ▼ [:,:,:3]  → BGR (bỏ alpha, 0 copy)
  │
  ▼ _resize_crop(): INTER_LANCZOS4 center-crop → 240×240
  │
  ▼ _apply_sharpen(level=2): unsharp mask 3×3
  │
  ▼ cv2.imencode(".jpg", quality=90) → ~8–12KB JPEG
  │
  ▼ HTTP /frame/<ch>/<ms> (Flask, keep-alive)
  ──────────────── WiFi ─────────────────
  ▼ esp_http_client_read() → frame_buf (PSRAM)
  │
  ▼ jpeg_dec_process() → decoded[nxt] (PSRAM, RGB565)
  │
  ▼ audio sync wait (interpolation, 2ms resolution)
  │
  ▼ draw_frame(): memcpy 20 dòng → dma_buf (Internal)
  │
  ▼ esp_lcd_panel_draw_bitmap() × 12 lần  ← DMA SPI
  │
  ▼ LCD 1.54" TFT 240×240
```

**Kết quả thực tế:**
- Hình nét nhờ Lanczos4 + sharpen
- Không xé hình nhờ ping-pong buffer + DMA_LINE_ROWS=20
- Không lag nhờ persistent HTTP + FPS pacing + pre-fetch
- A/V đồng bộ nhờ 1-process ffmpeg + interpolation sync
