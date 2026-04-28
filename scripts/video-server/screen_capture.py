"""
Live screen capture module for MiniTV Video Server.
Captures the primary monitor at target FPS, resizes to 240×240 JPEG.
Requires: mss, opencv-python-headless, numpy
"""

import threading
import time
import cv2
import numpy as np

try:
    import mss
    MSS_AVAILABLE = True
except ImportError:
    MSS_AVAILABLE = False


class ScreenCapture:
    def __init__(self, target_size=(240, 240), fps=15, jpeg_quality=90,
                 crop_mode='crop', sharpen=2):
        self.target_size = target_size
        self._fps = fps
        self._jpeg_quality = jpeg_quality
        self._crop_mode = crop_mode   # 'crop' | 'letterbox'
        self._sharpen = sharpen       # 0=none 1=soft 2=medium 3=strong
        self._config_lock = threading.Lock()
        self._frame = None
        self._lock = threading.Lock()
        self._running = False
        self._thread = None

    # ── Public config API (thread-safe) ─────────────────────────

    def update_config(self, fps=None, jpeg_quality=None, crop_mode=None, sharpen=None):
        with self._config_lock:
            if fps is not None:
                self._fps = max(1, min(30, int(fps)))
            if jpeg_quality is not None:
                self._jpeg_quality = max(30, min(100, int(jpeg_quality)))
            if crop_mode is not None and crop_mode in ('crop', 'letterbox'):
                self._crop_mode = crop_mode
            if sharpen is not None:
                self._sharpen = max(0, min(3, int(sharpen)))

    def get_config(self):
        with self._config_lock:
            return {
                'fps': self._fps,
                'jpeg_quality': self._jpeg_quality,
                'crop_mode': self._crop_mode,
                'sharpen': self._sharpen,
            }

    @property
    def fps(self):
        with self._config_lock:
            return self._fps

    # ── Lifecycle ───────────────────────────────────────────────

    def start(self):
        if not MSS_AVAILABLE:
            raise RuntimeError("mss library not installed")
        self._running = True
        self._thread = threading.Thread(target=self._capture_loop, daemon=True)
        self._thread.start()

    def stop(self):
        self._running = False
        if self._thread:
            self._thread.join(timeout=2)

    def get_frame(self):
        """Return latest JPEG frame bytes, or None."""
        with self._lock:
            return self._frame

    # ── Capture loop ────────────────────────────────────────────

    def _capture_loop(self):
        while self._running:
            try:
                with mss.mss() as sct:
                    monitors = sct.monitors
                    if len(monitors) < 2:
                        print("Screen capture: no accessible monitor found, retrying in 3s")
                        time.sleep(3)
                        continue
                    monitor = monitors[1]  # Primary monitor
                    print(f"Screen capture: {monitor['width']}x{monitor['height']} "
                          f"-> {self.target_size[0]}x{self.target_size[1]}")

                    while self._running:
                        # Read current config each frame (enables real-time UI updates)
                        with self._config_lock:
                            fps       = self._fps
                            quality   = self._jpeg_quality
                            crop_mode = self._crop_mode
                            sharpen   = self._sharpen

                        t0 = time.monotonic()
                        encode_params = [int(cv2.IMWRITE_JPEG_QUALITY), quality]

                        # Grab screenshot (BGRA)
                        img = sct.grab(monitor)
                        frame = np.array(img)[:, :, :3]  # Drop alpha → BGR

                        if crop_mode == 'crop':
                            frame = self._resize_crop(frame, sharpen)
                        else:
                            frame = self._resize_letterbox(frame, sharpen)

                        _, buf = cv2.imencode(".jpg", frame, encode_params)
                        with self._lock:
                            self._frame = buf.tobytes()

                        elapsed = time.monotonic() - t0
                        interval = 1.0 / fps
                        if elapsed < interval:
                            time.sleep(interval - elapsed)
            except Exception as e:
                print(f"Screen capture error: {e!r} — retrying in 1s")
                time.sleep(1)

    # ── Resize methods ──────────────────────────────────────────

    def _resize_crop(self, frame, sharpen=2):
        """Center square crop → scale to target_size. No black bars, max detail."""
        tw, th = self.target_size
        h, w = frame.shape[:2]
        size = min(w, h)
        x0 = (w - size) // 2
        y0 = (h - size) // 2
        cropped = frame[y0:y0 + size, x0:x0 + size]
        resized = cv2.resize(cropped, (tw, th), interpolation=cv2.INTER_LANCZOS4)
        return self._apply_sharpen(resized, sharpen)

    def _resize_letterbox(self, frame, sharpen=2):
        """Fit full screen into target_size with black padding (nothing cropped)."""
        tw, th = self.target_size
        h, w = frame.shape[:2]
        scale = min(tw / w, th / h)
        new_w, new_h = int(w * scale), int(h * scale)
        resized = cv2.resize(frame, (new_w, new_h), interpolation=cv2.INTER_LANCZOS4)
        resized = self._apply_sharpen(resized, sharpen)
        canvas = np.zeros((th, tw, 3), dtype=np.uint8)
        x = (tw - new_w) // 2
        y = (th - new_h) // 2
        canvas[y:y + new_h, x:x + new_w] = resized
        return canvas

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
