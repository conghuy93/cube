# Debug Lag Stream YouTube — Hướng dẫn phân tích & fix

## Tổng quan hệ thống

```
[ESP32-S3] ← WiFi HTTP → [Server PC port 8001]
  VideoTask: GET /frame/1/<ms>   → server trả JPEG (luôn là frame mới nhất, bỏ qua ms!)
  AudioTask: GET /audio/1/<pos>/<len>  → server trả PCM u8
```

**File client (ESP32):** `main/boards/xiaozhi-ai-iot-vietnam-lcd-2.8/stream_minitv.cc`  
**File server (PC):** `xiaozhi_final.py` hàm `esp32_get_frame()` (line ~24690)  
**Server đang chạy:** `miniZ_MCP_v4.4.1.exe` trên port 8001  
**Server source:** `F:\miniz_pctool - Copy\Xiaozhi_MCP_v4.3.0_DUAL_AI\`

---

## Triệu chứng đã quan sát (log thực tế)

```
I StreamTV: Channel 1: RADWIMPS... (10776 frames, 449s)
I StreamTV: Audio task started, ch=1, audio_length=7184000 bytes
I StreamTV: Video task started, ch=1, frame_ms=41, has_audio=1, first_frame=240x240
W StreamTV: [F1] OVERRUN: net=?ms dec=?ms draw=?ms jpeg=29B vidT=0ms   ← F1 trở đi đều lỗi
W StreamTV: [F2] OVERRUN: jpeg=54B vidT=0ms
...
I StreamTV: [F30] FPS=9.3 target=24 overrun=30 | jpeg=70B rssi=0dBm heap_int=8 psram=0
```

**Pattern rõ ràng:**
| Metric | Giá trị | Bình thường |
|--------|---------|-------------|
| `first_frame` | **240×240 valid** | ✅ OK — frame t=0 đúng |
| `jpeg=` F1+ | **10–546 bytes** | ❌ Phải là 5,000–50,000 bytes |
| `vidT=` | **luôn 0ms** | ❌ Phải tăng theo thời gian |
| `overrun` | **30/30** | ❌ 100% frames lag |
| `FPS` | **8–15** | ❌ Target 24 |
| `rssi` | **0 dBm** | ❌ Sai (bug log, xem bên dưới) |
| `heap_int=8`, `psram=0` | **Vô nghĩa** | ❌ Bug log format |

---

## Bug 1 — Log format sai `%lld` (ĐÃ FIX)

**Nguyên nhân:** ESP-IDF không hỗ trợ `%lld` trong `ESP_LOGI/LOGW`. In ra `ldms` thay vì giá trị thực.

**Trạng thái:** ĐÃ FIX trong `stream_minitv.cc` — thay hết `%lld` bằng `%d` + cast `(int)`.

**Sau khi rebuild**, log sẽ hiển thị đúng:
```
W StreamTV: [F5] OVERRUN 68ms: net=45ms dec=8ms draw=3ms jpeg=29B vidT=0ms
I StreamTV: [F30] FPS=9.3 target=24 overrun=18 | net=42ms dec=7ms draw=3ms loop=107ms | jpeg=70B rssi=-65dBm heap_int=45120 psram=2097152
```

---

## Bug 2 — `vidT=0ms` luôn bằng 0 (Root Cause ESP32)

**File:** `stream_minitv.cc`, hàm `VideoTask`, trong vòng lặp chính

**Code gây lỗi:**
```cpp
// Tính video_time_ms từ audio clock
if (has_audio) {
    int64_t a_base  = self->audio_time_ms_;         // biến atomic
    int64_t a_wall  = self->audio_update_wall_ms_;  // = 0 lúc VideoTask start!
    int64_t elapsed = (a_wall > 0)                  // a_wall = 0 → elapsed = 0 mãi
        ? (esp_timer_get_time()/1000 - a_wall) : 0;
    video_time_ms = (int)(a_base + elapsed);        // = 0 + 0 = 0
}
```

**Nguyên nhân:** `audio_update_wall_ms_` được init = 0 trong header. AudioTask set giá trị này SAU khi video frame loop đầu tiên chạy. Có window thời gian ngắn (~50ms) mà video_time_ms = 0. Tuy nhiên server **bỏ qua ms** nên điều này không ảnh hưởng đến frame trả về.

**Tác động thực sự:** Không gây lag. Server ignore ms dù sao.

---

## Bug 3 — Server trả JPEG nhỏ 10–546 bytes (Root Cause thực sự)

**File server:** `xiaozhi_final.py` hàm `esp32_get_frame(ch, ms)`

**Code server (hiện tại):**
```python
@app.get("/frame/{ch}/{ms}")
def esp32_get_frame(ch: int, ms: int):
    # ⚠️ ms BỊ BỎ QUA hoàn toàn — luôn trả live frame mới nhất
    if ch == 1:
        yt = get_youtube_state()
        frame_bytes = yt.get_frame()   # = self._current_frame
    ...
    if not frame_bytes:
        return _Resp(status_code=503)  # Nếu chưa có frame → 503
    return _Resp(content=frame_bytes, media_type="image/jpeg")
```

**Phân tích log:**
- `first_frame=240x240` → GET /frame/1/0 lần đầu nhận JPEG hợp lệ ✅
- F1-F∞ = 10–546 bytes → YouTube stream **chưa ready** / frame buffer rỗng

**Các nguyên nhân có thể của jpeg nhỏ:**

### Nguyên nhân 3a: ffmpeg chưa decode kịp (khả năng cao nhất)
- YouTube `start()` launch ffmpeg trong background thread
- `_current_frame` ban đầu = frame t=0 (thumbnail/placeholder nhỏ)
- ffmpeg cần vài giây để buffer và decode frame đầu tiên có chất lượng tốt
- ESP32 liên tục poll → nhận cùng 1 frame cũ hoặc placeholder nhỏ

### Nguyên nhân 3b: Server rate-limit / throttle
- ESP32 request ~10-15 req/s, server không kịp encode JPEG mới cho mỗi request
- Trả về cache cũ hoặc placeholder

### Nguyên nhân 3c: `miniZ_MCP_v4.4.1.exe` khác với source đã sửa
- Exe đang chạy có thể có logic khác Python source
- Cần test với Python source để so sánh

---

## Cách debug bước tiếp

### Bước 1: Test server trực tiếp từ browser/curl
```bash
# Kiểm tra frame YouTube trả về bao nhiêu bytes
curl -v http://192.168.0.216:8001/frame/1/0 -o frame_test.jpg
# Xem file: nếu nhỏ (<1KB) → server lỗi, nếu lớn (>5KB) → lỗi ở ESP32

# Test nhiều lần liên tiếp
for /L %i in (1,1,10) do curl -s http://192.168.0.216:8001/frame/1/0 -o frame_%i.jpg
# Xem kích thước các file
dir frame_*.jpg
```

### Bước 2: Xem log server
Mở terminal chạy server và tìm log khi ESP32 play channel 1:
- Có báo lỗi gì không?
- ffmpeg có crash không?
- `/frame/1/0` có được gọi hàng trăm lần liên tiếp không?

### Bước 3: Rebuild + flash firmware mới (đã fix %lld)
```bat
cd /d F:\code\anhyninoki-b8~\anhyninoki-
& "C:\Espressif\python_env\idf5.5_py3.11_env\Scripts\python.exe" ^
  "C:\Espressif\frameworks\esp-idf-v5.5.2\tools\idf.py" flash -p COM10
```

Sau khi flash, log sẽ hiện timing thật — xác định bottle-neck ở `net=`, `dec=` hay `draw=`.

### Bước 4: Chạy Python source thay exe
```bat
cd "F:\miniz_pctool - Copy\Xiaozhi_MCP_v4.3.0_DUAL_AI"
.venv\Scripts\python.exe xiaozhi_final.py
```
Nếu Python source hoạt động tốt hơn exe → cần rebuild exe.

---

## Hướng fix có thể

### Fix A: Thêm frame cache server-side (nếu lỗi là rate-limit)
Trong `xiaozhi_final.py`, thêm cache 3–5 frame để ESP32 không nhận rác:
```python
_last_valid_frame_by_ch: dict[int, bytes] = {}

@app.get("/frame/{ch}/{ms}")
def esp32_get_frame(ch: int, ms: int):
    if ch == 1:
        frame_bytes = get_youtube_state().get_frame()
    ...
    if frame_bytes and len(frame_bytes) > 1000:  # JPEG hợp lệ phải > 1KB
        _last_valid_frame_by_ch[ch] = frame_bytes
    elif ch in _last_valid_frame_by_ch:
        frame_bytes = _last_valid_frame_by_ch[ch]  # fallback frame cũ
    if not frame_bytes:
        return _Resp(status_code=503)
    return _Resp(content=frame_bytes, ...)
```

### Fix B: Thêm validation JPEG trước khi decode (ESP32-side)
Trong `fetch_decode` lambda trong `stream_minitv.cc`:
```cpp
// Kiểm tra JPEG magic bytes (FF D8 FF)
if (total < 1000 || frame_buf[0] != 0xFF || frame_buf[1] != 0xD8) {
    ESP_LOGW(TAG, "Invalid JPEG: %d bytes, magic=%02X%02X", total, frame_buf[0], frame_buf[1]);
    return {0, 0, total, t1 - t0, 0};  // skip decode
}
```

### Fix C: Giảm FPS target xuống 15 cho YouTube (server bottleneck)
Trong `stream_minitv.h`:
```cpp
// Hoặc set trực tiếp trong Play() khi kênh là YouTube
int frame_ms = 1000 / 15;  // 15 fps thay vì 24 fps
```

### Fix D: Timeout/retry khi nhận frame nhỏ (ESP32-side)
Thêm retry khi frame không hợp lệ, tối đa 3 lần:
```cpp
FrameInfo nxt_info = {0,0,0,0,0};
for (int retry = 0; retry < 3 && nxt_info.jpeg_bytes < 1000; retry++) {
    nxt_info = fetch_decode(video_time_ms, decoded[nxt]);
    if (nxt_info.jpeg_bytes < 1000) vTaskDelay(pdMS_TO_TICKS(20));
}
```

---

## Trạng thái file đã sửa

| File | Thay đổi | Trạng thái |
|------|---------|-----------|
| `stream_minitv.cc` | Fix `%lld` → `%d` trong tất cả ESP_LOG | ✅ Done |
| `stream_minitv.cc` | Thêm timing: `fetch_ms`, `decode_ms`, `draw_ms` vào FrameInfo | ✅ Done |
| `stream_minitv.cc` | Per-frame OVERRUN log (>10ms late) | ✅ Done |
| `stream_minitv.cc` | Periodic summary mỗi 30 frame (FPS, avg timing, RSSI, heap) | ✅ Done |
| `screen_stream.py` | Thêm `gpu_mem_used/total`, `disk_used_gb`, `cpu_fan`, `gpu_fan`, `gpu_freq_mhz` | ✅ Done |
| `pc_info_display.cc` | Fix `gpu_mem` parse, network delta, disk, fan, clock format | ✅ Done |

---

## Checklist khi AI fix tiếp

- [ ] Chạy `curl http://192.168.0.216:8001/frame/1/0 -o test.jpg` → xem size
- [ ] Rebuild firmware với fix `%lld` → xem `net=Xms` thực tế
- [ ] Nếu `net > 100ms` → bottleneck ở mạng hoặc server decode JPEG chậm
- [ ] Nếu `net < 30ms` → bottleneck ở ESP32 decode hoặc blit to LCD
- [ ] Kiểm tra `rssi=` sau fix — nếu < -75dBm → WiFi yếu gây lag
- [ ] Thêm JPEG size validation trong `fetch_decode` để bỏ qua frame rác
- [ ] Xem xét giảm `target=24` xuống `target=15` nếu server không kịp encode
