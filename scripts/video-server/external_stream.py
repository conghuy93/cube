"""
External stream channel — YouTube, TikTok, v.v.
Kiến trúc: MỘT ffmpeg process xử lý cả video lẫn audio để đảm bảo đồng bộ PTS:
  - Video → stdout (raw BGR) → FPS pacing → JPEG encode
  - Audio → TCP socket (localhost) → ring buffer
  ffmpeg tự căn chỉnh PTS video/audio, loại bỏ lệch phase giữa 2 CDN stream.
"""

import socket as _socket
import threading
import subprocess
import time
import cv2
import numpy as np

MAX_AUDIO_BUFFER = 16000 * 1800  # 30 phút


class ExternalStream:
    def __init__(self, target_size=(240, 240), fps=15, sample_rate=16000):
        self.target_size = target_size
        self.sample_rate = sample_rate

        self._config_lock  = threading.Lock()
        self._fps          = fps
        self._jpeg_quality = 90
        self._crop_mode    = 'crop'
        self._sharpen      = 2      # 0=off 1=soft 2=medium 3=strong

        self._frame      = None
        self._frame_lock = threading.Lock()

        self._audio_buf     = bytearray()
        self._audio_lock    = threading.Lock()
        self._audio_written = 0
        self._audio_epoch   = 0   # offset: ESP32 pos=0 → vị trí này trong buffer
        self._running    = False
        self._v_proc     = None
        self._audio_conn = None   # TCP connection nhận audio từ ffmpeg
        self._threads    = []

        self.status = "idle"
        self.error  = None

    # ── Config ──────────────────────────────────────────────────

    def update_config(self, fps=None, jpeg_quality=None,
                      crop_mode=None, sharpen=None):
        with self._config_lock:
            if fps is not None:
                self._fps = max(1, min(30, int(fps)))
            if jpeg_quality is not None:
                self._jpeg_quality = max(30, min(100, int(jpeg_quality)))
            if crop_mode is not None and crop_mode in ('crop', 'letterbox'):
                self._crop_mode = crop_mode
            if sharpen is not None:
                self._sharpen = max(0, min(3, int(sharpen)))

    def get_config(self) -> dict:
        with self._config_lock:
            return {
                'fps': self._fps,
                'jpeg_quality': self._jpeg_quality,
                'crop_mode': self._crop_mode,
                'sharpen': self._sharpen,
            }

    # ── Public API ──────────────────────────────────────────────

    def set_url(self, url: str):
        self._stop_internal()
        self._url           = url
        self.error          = None
        self.status         = "resolving"
        self._audio_buf     = bytearray()
        self._audio_written = 0
        self._audio_epoch   = 0
        self._frame         = None
        self._running       = True
        t = threading.Thread(target=self._main_loop, daemon=True)
        self._threads = [t]
        t.start()

    def stop(self):
        self._stop_internal()
        self._url   = None
        self.status = "idle"
        self.error  = None

    def get_frame(self):
        with self._frame_lock:
            return self._frame

    def get_audio(self, start: int, length: int) -> bytes:
        with self._audio_lock:
            # Auto-resync: sync() bị gọi trước khi stream bắt đầu (epoch=0, _audio_written=0).
            # Khi audio đã bắt đầu chảy, tự động nhảy epoch đến live edge để tránh A/V desync.
            # Chỉ trigger khi start==0 (ESP32 vừa bắt đầu play, chưa advance pos).
            if start == 0 and self._audio_epoch == 0 and self._audio_written > length:
                self._audio_epoch = max(0, self._audio_written - length)

            actual_start = start + self._audio_epoch
            buf_start = self._audio_written - len(self._audio_buf)
            if actual_start + length <= buf_start or actual_start >= self._audio_written:
                return b''
            lo = max(0, actual_start - buf_start)
            hi = min(len(self._audio_buf), actual_start + length - buf_start)
            return bytes(self._audio_buf[lo:hi])

    def get_audio_length(self) -> int:
        return 24 * 3600 * self.sample_rate  # 24h, ESP32 khong loop audio

    def sync(self):
        """Goi khi ESP32 query /channel_info truoc Play.
        Dat epoch = vi tri audio hien tai -> pos=0 cua ESP32 khop voi live edge.
        Fix lech A/V khi re-enter.
        """
        with self._audio_lock:
            self._audio_epoch = self._audio_written

    def get_status(self) -> dict:
        cfg = self.get_config()
        return {
            "status": self.status, "url": self._url, "error": self.error,
            "fps": cfg['fps'], "jpeg_quality": cfg['jpeg_quality'],
            "crop_mode": cfg['crop_mode'], "sharpen": cfg['sharpen'],
        }

    # ── Internal ────────────────────────────────────────────────

    def _stop_internal(self):
        self._running = False
        # Đóng TCP audio connection trước để audio thread thoát
        if self._audio_conn:
            try:
                self._audio_conn.close()
            except Exception:
                pass
            self._audio_conn = None
        if self._v_proc:
            try:
                self._v_proc.kill()
            except Exception:
                pass
            self._v_proc = None
        for t in self._threads:
            t.join(timeout=3)
        self._threads = []

    def _resolve(self, url: str):
        result = subprocess.run(
            [
                "yt-dlp",
                "-f", "bestvideo[height<=480][ext=mp4]+bestaudio[ext=m4a]"
                      "/best[height<=480][ext=mp4]/best",
                "--get-url", url,
            ],
            capture_output=True, text=True, timeout=60,
        )
        if result.returncode != 0:
            raise RuntimeError(result.stderr.strip() or "yt-dlp failed")
        urls = [u.strip() for u in result.stdout.strip().split("\n") if u.strip()]
        if not urls:
            raise RuntimeError("yt-dlp returned no URLs")
        return urls[0], urls[1] if len(urls) > 1 else urls[0]

    def _main_loop(self):
        srv = None
        try:
            video_url, audio_url = self._resolve(self._url)
            if not self._running:
                return
            self.status = "streaming"

            w, h = self.target_size
            with self._config_lock:
                fps = self._fps
                crop_mode = self._crop_mode

            # ── Tạo TCP server để nhận audio từ ffmpeg ───────────────────
            srv = _socket.socket(_socket.AF_INET, _socket.SOCK_STREAM)
            srv.setsockopt(_socket.SOL_SOCKET, _socket.SO_REUSEADDR, 1)
            srv.bind(('127.0.0.1', 0))
            audio_port = srv.getsockname()[1]
            srv.listen(1)
            srv.settimeout(30)

            # ── 1 ffmpeg process: video→stdout, audio→TCP ────────────────
            # Dùng 1 process để ffmpeg tự căn PTS, tránh lệch phase A/V
            rc = ["-reconnect", "1", "-reconnect_streamed", "1",
                  "-reconnect_delay_max", "5"]

            if video_url == audio_url:
                # Combined stream (1 URL) — ffmpeg tự xử lý sync nội bộ
                inputs = rc + ["-i", video_url]
                v_map, a_map = "0:v", "0:a"
            else:
                # YouTube tách video/audio — 2 input, ffmpeg căn PTS
                inputs = rc + ["-i", video_url] + rc + ["-i", audio_url]
                v_map, a_map = "0:v", "1:a"

            cmd = (
                ["ffmpeg", "-loglevel", "error"]
                + inputs
                + [
                    # Video: raw BGR tới stdout, force đúng fps
                    "-map", v_map,
                    "-vf", (
                        f"crop=ih:ih:(iw-ih)/2:0,scale={w}:{h}"
                        if crop_mode == 'crop' else
                        f"scale={w}:{h}:force_original_aspect_ratio=decrease,"
                        f"pad={w}:{h}:(ow-iw)/2:(oh-ih)/2"
                    ),
                    "-r", str(fps),
                    "-f", "rawvideo", "-pix_fmt", "bgr24", "pipe:1",
                    # Audio: PCM u8 tới TCP socket
                    "-map", a_map,
                    "-acodec", "pcm_u8",
                    "-ar", str(self.sample_rate), "-ac", "1",
                    "-f", "u8", f"tcp://127.0.0.1:{audio_port}",
                ]
            )

            self._v_proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)

            # Chờ ffmpeg kết nối TCP để gửi audio
            try:
                conn, _ = srv.accept()
            except _socket.timeout:
                raise RuntimeError(
                    "ffmpeg không kết nối audio TCP — kiểm tra ffmpeg/yt-dlp")
            finally:
                srv.close()
                srv = None

            self._audio_conn = conn
            at = threading.Thread(
                target=self._audio_loop, args=(conn,), daemon=True)
            at.start()
            self._threads.append(at)

            # ── Vòng lặp video: đọc BGR → sharpen → JPEG → FPS pacing ───
            frame_bytes = w * h * 3
            while self._running:
                with self._config_lock:
                    quality = self._jpeg_quality
                    sharpen = self._sharpen
                    cur_fps = self._fps

                t0 = time.monotonic()

                raw = self._v_proc.stdout.read(frame_bytes)
                if len(raw) < frame_bytes:
                    break

                frame = np.frombuffer(raw, dtype=np.uint8).reshape((h, w, 3))
                frame = self._apply_sharpen(frame, sharpen)

                _, buf = cv2.imencode(
                    ".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
                with self._frame_lock:
                    self._frame = buf.tobytes()

                elapsed  = time.monotonic() - t0
                interval = 1.0 / cur_fps
                if elapsed < interval:
                    time.sleep(interval - elapsed)

            if self._running:
                self.status = "ended"
            self._running = False

        except Exception as exc:
            self.status = "error"
            self.error  = str(exc)
            self._running = False
        finally:
            if srv:
                srv.close()

    def _audio_loop(self, conn: _socket.socket):
        """Đọc PCM u8 từ TCP socket ffmpeg gửi → ring buffer."""
        chunk = self.sample_rate  # 1s = 16000 bytes
        try:
            bf = conn.makefile('rb', buffering=chunk * 2)
            while self._running:
                data = bf.read(chunk)
                if not data:
                    break
                with self._audio_lock:
                    self._audio_buf.extend(data)
                    self._audio_written += len(data)
                    if len(self._audio_buf) > MAX_AUDIO_BUFFER:
                        trim = len(self._audio_buf) - MAX_AUDIO_BUFFER
                        del self._audio_buf[:trim]
        except Exception:
            pass
        finally:
            try:
                conn.close()
            except Exception:
                pass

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

