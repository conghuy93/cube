# MiniTV Video Server — Hướng Dẫn Sử Dụng

Server Flask phục vụ video/audio cho ESP32 MiniTV qua giao thức HTTP.

---

## Yêu Cầu

- **Python 3.10+** (khuyến nghị 3.11 hoặc 3.14)
- **ffmpeg** — cài trên máy, thêm vào PATH
- **yt-dlp** — tự động cài qua pip
- Windows 10/11 (screen capture dùng `mss`, chỉ chạy native — không chạy được trong Docker)

---

## Cách 1: Chạy Nhanh (PowerShell Script)

```powershell
cd scripts\video-server
.\run_with_screen.ps1
```

Script tự động:
- Tạo virtual environment `venv/` nếu chưa có
- Cài đặt dependencies
- Khởi động server tại `http://0.0.0.0:8888` với screen capture bật

---

## Cách 2: Chạy Thủ Công

### Bước 1 — Tạo virtual environment (chỉ làm 1 lần)

```powershell
cd scripts\video-server
python -m venv venv
```

### Bước 2 — Cài dependencies (chỉ làm 1 lần)

```powershell
.\venv\Scripts\pip install flask opencv-python-headless numpy mss yt-dlp
```

### Bước 3 — Khởi động server

**Với screen capture (Desktop → kênh TV):**
```powershell
$env:ENABLE_SCREEN = "1"
.\venv\Scripts\python.exe app.py
```

**Không có screen capture (chỉ phát file video):**
```powershell
.\venv\Scripts\python.exe app.py
```

Server chạy tại: `http://0.0.0.0:8888`  
Truy cập Web UI: `http://localhost:8888`

---

## Thêm Phim Vào Server

Đặt file `.avi` đã convert vào thư mục `movies/`.

### Convert video sang định dạng tương thích (dùng ffmpeg):

```powershell
ffmpeg -i input.mp4 `
  -vf "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2" `
  -r 15 -c:v mjpeg -q:v 5 `
  -acodec pcm_u8 -ar 16000 -ac 1 `
  movies\output.avi
```

### Hoặc dùng Docker converter (convert hàng loạt):

```powershell
cd scripts\video-server
# Đặt file .mp4/.mkv/.mov vào movies/ trước
docker compose run --rm converter
```

---

## Stream YouTube / TikTok / URL Ngoài

1. Mở Web UI: `http://<IP-máy-tính>:8888`
2. Tab **"External Stream"** → dán link YouTube/TikTok/... → **▶ Phát**
3. ESP32 tự động nhận kênh mới

Yêu cầu: `yt-dlp` và `ffmpeg` cài trên máy.

---

## Cài URL Server Trên ESP32

Mặc định firmware dùng `http://192.168.0.216:8888`. Để đổi sang IP máy tính khác:

1. Mở Web UI ESP32: `http://<IP-ESP32>/`
2. Vào tab **"Stream Nhạc Online"**
3. Cuộn xuống mục **"📺 Video Server (MiniTV)"**
4. Nhập IP máy tính của bạn, ví dụ: `http://192.168.1.50:8888`
5. Nhấn **✅ Lưu** — ESP32 lưu vào NVS, có hiệu lực ngay lần mở TV tiếp theo

---

## Xem IP Máy Tính

```powershell
(Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.InterfaceAlias -notmatch "Loopback" }).IPAddress
```

---

## Kênh TV

| Kênh | Loại | Mô tả |
|------|------|-------|
| 0, 1, 2... | `video` | File `.avi` trong thư mục `movies/` |
| Kế tiếp | `screen` | Desktop màn hình (nếu `ENABLE_SCREEN=1`) |
| Cuối | `external` | Stream YouTube/TikTok/URL ngoài |

---

## Dừng Server

```
Ctrl+C
```

Hoặc dừng process Python:
```powershell
Stop-Process -Name python -ErrorAction SilentlyContinue
```

---

## Lỗi Thường Gặp

| Lỗi | Nguyên nhân | Giải pháp |
|-----|-------------|-----------|
| `Port 8888 already in use` | Server cũ chưa tắt | `Stop-Process -Name python` |
| `No module named 'mss'` | Chưa cài trong venv | `pip install mss` |
| `yt-dlp: command not found` | ffmpeg chưa cài | Cài ffmpeg, thêm vào PATH |
| Screen capture không hiện | Docker không hỗ trợ | Chạy native (không dùng Docker) |
| ESP32 không kết nối được | Sai IP server | Đổi URL trong Web UI ESP32 |
