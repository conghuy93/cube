# Hướng dẫn Stream Video & Desktop lên MiniTV (ESP32-S3)

## Tổng quan kiến trúc

```
┌─────────────────────┐        HTTP/JSON         ┌──────────────────────┐
│   PC / Server       │ ──────────────────────►  │   ESP32-S3 (MiniTV)  │
│                     │                           │                      │
│  Flask Video Server │   /channel_info           │  stream_minitv.cc    │
│  port 8888          │   /frame/<ch>/<ms>        │  VideoTask (JPEG)    │
│                     │   /audio/<ch>/<s>/<len>   │  AudioTask (PCM u8)  │
└─────────────────────┘                           └──────────────────────┘
         │
    ┌────┴────┐
    │ movies/ │  ← file .mp4/.avi (video có sẵn)
    └─────────┘
    ┌──────────────┐
    │ mss capture  │  ← màn hình desktop realtime (khi ENABLE_SCREEN=1)
    └──────────────┘
```

**Luồng hoạt động:**
1. ESP32 gọi `/channel_info` → nhận danh sách kênh (tên, độ dài audio, số frame)
2. ESP32 bật UI chọn kênh → người dùng chọn bằng nút Vol+/Vol-/BOOT
3. ESP32 bắt đầu `VideoTask` + `AudioTask` chạy song song
4. `VideoTask` gọi `/frame/<ch>/<ms>` liên tục theo timestamp
5. `AudioTask` gọi `/audio/<ch>/<start>/<len>` lấy PCM u8 để phát loa

---

## Phần 1 — Stream Video từ file MP4

### 1.1 Chuẩn bị video

Chuyển đổi video sang định dạng tương thích (khuyến nghị):

```bash
# Resize về 240x240, 15fps, audio mono 16kHz
ffmpeg -i input.mp4 -vf "scale=240:240:force_original_aspect_ratio=increase,crop=240:240" \
       -r 15 -ar 16000 -ac 1 output.mp4
```

> **Lưu ý**: Server tự xử lý resize và extract audio — bạn chỉ cần đặt file `.mp4` vào thư mục `movies/`, không bắt buộc phải pre-process.

### 1.2 Đặt file vào thư mục movies

```
scripts/video-server/
└── movies/
    ├── my_video.mp4
    ├── anime_op.mp4
    └── ...
```

Server tự scan toàn bộ file trong `movies/` khi khởi động. Tên file (không có extension) sẽ là tên kênh hiển thị trên ESP32.

### 1.3 Khởi động server (Docker — khuyến nghị cho video thuần)

```powershell
cd scripts\video-server
docker compose up -d
```

Server sẽ chạy tại `http://0.0.0.0:8888`.  
Lần đầu chạy sẽ extract + cache frames (mất vài phút tùy video dài).

**Kiểm tra:**
```powershell
curl http://192.168.0.XXX:8888/channel_info
```

Kết quả mẫu:
```json
[
  {
    "name": "my_video",
    "audio_length": 2048000,
    "duration_ms": 128000,
    "frame_count": 1920
  }
]
```

### 1.4 Cấu hình IP trong firmware

Sửa `stream_minitv.h`:
```cpp
std::string server_url_ = "http://192.168.0.XXX:8888";
```

Thay `<YOUR_SERVER_IP>` bằng IP máy chạy server của bạn.

### 1.5 Cache video

Server cache frames đã extract vào thư mục `cache/` (gzip pickle). Lần chạy lại sẽ load từ cache, không extract lại.

```
scripts/video-server/
└── cache/
    └── my_video_240x240_16000hz_15fps.pkl.gz
```

Để force re-extract: xóa file trong `cache/` hoặc xóa toàn bộ thư mục.

---

## Phần 2 — Stream Desktop (Screen Capture)

> **Quan trọng**: Docker **không thể** truy cập màn hình host. Phải chạy server **natively** (không phải Docker) khi dùng screen capture.

### 2.1 Yêu cầu hệ thống

| Thư viện | Vai trò |
|----------|---------|
| `mss` | Chụp màn hình nhanh (cross-platform) |
| `opencv-python-headless` | Resize + encode JPEG |
| `numpy` | Xử lý array ảnh |
| `flask` | HTTP server |

### 2.2 Cách chạy nhanh (script tự động)

```powershell
cd scripts\video-server
.\run_with_screen.ps1
```

Script này tự động:
1. Tạo virtual environment Python (`venv/`)
2. Cài đặt tất cả dependencies
3. Set `ENABLE_SCREEN=1`
4. Chạy `app.py`

### 2.3 Cách chạy thủ công

```powershell
cd scripts\video-server

# Tạo venv lần đầu
python -m venv venv
.\venv\Scripts\Activate.ps1

# Cài dependencies
pip install flask opencv-python-headless numpy mss

# Chạy với screen capture bật
$env:ENABLE_SCREEN = "1"
python app.py
```

### 2.4 Kênh Desktop trên ESP32

Sau khi server chạy với `ENABLE_SCREEN=1`, kênh Desktop sẽ xuất hiện cuối danh sách:

```json
{
  "name": "Desktop Screen",
  "audio_length": 0,
  "duration_ms": 86400000,
  "frame_count": 1296000
}
```

- `audio_length: 0` → không có audio, chỉ xem hình
- `duration_ms: 86400000` (24h) → ESP32 không bao giờ reset loop

Trên ESP32, chọn kênh **Desktop Screen** trong menu chọn kênh (Vol+/Vol- để di chuyển, BOOT để xác nhận).

### 2.5 Cách hoạt động của screen capture

```
Màn hình Desktop
      │
      ▼
mss.grab(monitor)          ← chụp BGRA nhanh nhất có thể
      │
      ▼
numpy array [:,:,:3]       ← bỏ kênh alpha → BGR
      │
      ▼
letterbox resize 240×240   ← giữ tỉ lệ, thêm viền đen
      │
      ▼
cv2.imencode(".jpg", ...)  ← nén JPEG quality=60
      │
      ▼
self._frame (in-memory)    ← cập nhật mỗi ~67ms (15fps)
      │
      ▼
GET /frame/<SCREEN_CH>/<ms> ← ESP32 poll, ms bị bỏ qua
```

**Letterbox**: Màn hình desktop có tỉ lệ 16:9 hoặc khác → ảnh được thu nhỏ để vừa 240×240 với viền đen 2 bên.

### 2.6 Tùy chỉnh screen capture

Sửa trong `app.py`:
```python
screen_capture = ScreenCapture(
    target_size=(240, 240),   # kích thước output
    fps=15,                   # số frame/giây (giảm để tiết kiệm CPU)
    jpeg_quality=82           # chất lượng JPEG (1-100, giảm để giảm bandwidth)
)
```

---

## Phần 3 — Sử dụng trên ESP32

### 3.1 Bật Stream Mode

Nhấn **BOOT** khi thiết bị đang ở trạng thái idle → màn hình chọn kênh hiện ra.

### 3.2 Điều hướng chọn kênh

| Nút | Chức năng |
|-----|-----------|
| **Vol+** | Di chuyển lên trong danh sách |
| **Vol-** | Di chuyển xuống trong danh sách |
| **BOOT** (nhấn) | Xác nhận chọn kênh → bắt đầu phát |
| **BOOT** (giữ) | Thoát menu chọn kênh |

### 3.3 Trong khi đang phát

| Nút | Chức năng |
|-----|-----------|
| **BOOT** (nhấn) | Dừng stream, quay về màn hình chính |
| **BOOT** (nhấn 2 lần) | Thoát hoàn toàn |

### 3.4 Thông số stream (firmware)

Trong `stream_minitv.cc`:
```cpp
static constexpr int DMA_LINE_ROWS = 20;    // số dòng mỗi lần flush DMA
static constexpr int FRAME_RATE = 15;       // FPS target
static constexpr int AUDIO_CHUNK = 4096;    // bytes audio mỗi request
```

---

## Phần 4 — API Server

Tất cả endpoint đều là GET, không cần authentication.

| Endpoint | Mô tả |
|----------|-------|
| `GET /` | Web UI preview (trình duyệt) |
| `GET /channel_info` | JSON danh sách kênh |
| `GET /frame/<ch>/<ms>` | JPEG frame của kênh `ch` tại `ms` milliseconds |
| `GET /audio/<ch>/<start>/<length>` | PCM u8 mono 16kHz bytes `[start, start+length)` |

**Ví dụ:**
```bash
# Danh sách kênh
curl http://<YOUR_SERVER_IP>:8888/channel_info

# Frame tại 5000ms của kênh 0
curl http://<YOUR_SERVER_IP>:8888/frame/0/5000 --output frame.jpg

# 4096 bytes audio từ offset 8192 của kênh 0
curl http://<YOUR_SERVER_IP>:8888/audio/0/8192/4096 --output chunk.raw
```

---

## Phần 5 — Troubleshooting

### Server không nhận ra video
- Đảm bảo file nằm trong `movies/` (không phải subfolder)
- File phải có extension `.mp4`, `.avi`, `.mkv`, `.mov`
- `ffmpeg` phải được cài đặt trong môi trường chạy server

### Screen capture không bật
```
Screen capture not available: <error>
```
→ Kiểm tra `mss` đã cài chưa: `python -c "import mss; print('OK')"`  
→ Không chạy qua Docker khi cần screen capture

### ESP32 báo "Stream OFF" ngay lập tức
- Ping server: `curl http://<IP>:8888/channel_info`
- Kiểm tra IP trong `stream_minitv.h` khớp với IP máy
- Kiểm tra ESP32 và PC cùng mạng WiFi

### Video giật lag
- Giảm `jpeg_quality` trong `video_processor.py` (default 50)
- Giảm `DMA_LINE_ROWS` nếu màn hình bị tear
- Đảm bảo WiFi signal tốt (-70 dBm trở lên)

### Buttons bị lock trong stream mode
- Đây là lỗi đã được fix: `StopStreamMode()` giữ `stream_mode_ = true` cho đến khi `VideoTask` giải phóng LVGL lock
- Nếu vẫn xảy ra: nhấn **BOOT** 1 lần và chờ ~1 giây để stop task hoàn thành

---

## Phần 6 — Cấu trúc thư mục

```
scripts/video-server/
├── app.py                  ← Flask server chính
├── video_processor.py      ← extract frames + audio từ MP4
├── screen_capture.py       ← live desktop capture (mss)
├── requirements.txt        ← dependencies Python
├── Dockerfile              ← build Docker image
├── docker-compose.yml      ← chạy qua Docker (video only)
├── run_with_screen.ps1     ← script chạy native với screen capture
├── movies/                 ← đặt file video vào đây
│   └── *.mp4
└── cache/                  ← cache frames/audio (tự tạo)
    └── *.pkl.gz
```
