import subprocess
import os
import hashlib
import pickle
import gzip
import cv2
import numpy as np
import io


def resize_cover(frame, target_size):
    """Resize frame to cover target_size (crop to fill)."""
    target_width, target_height = target_size
    frame_height, frame_width = frame.shape[:2]
    aspect_ratio = frame_width / frame_height

    new_width = int(target_height * aspect_ratio)
    new_height = target_height
    if new_width < target_width:
        new_width = target_width
        new_height = int(target_width / aspect_ratio)

    frame_resized = cv2.resize(frame, (new_width, new_height))
    x_offset = (new_width - target_width) // 2
    y_offset = (new_height - target_height) // 2
    return frame_resized[y_offset:y_offset + target_height, x_offset:x_offset + target_width]


def extract_audio_pcm_u8(video_file, sample_rate=16000):
    """Extract audio as PCM unsigned 8-bit mono at given sample rate."""
    import tempfile, shutil
    with tempfile.NamedTemporaryFile(suffix=".raw", delete=False) as f:
        tmp = f.name
    try:
        if not shutil.which("ffmpeg"):
            raise Exception("ffmpeg not found")
        status = subprocess.call([
            "ffmpeg", "-i", video_file,
            "-f", "u8", "-acodec", "pcm_u8",
            "-ar", str(sample_rate), "-ac", "1",
            tmp, "-y"
        ], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        if status != 0:
            raise Exception(f"ffmpeg error: {status}")
        with open(tmp, "rb") as f:
            return f.read()
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def extract_video_frames(video_file, target_size, frame_rate=15, jpeg_quality=50):
    """Extract JPEG frames at given fps, resized to target_size."""
    frames = []
    cap = cv2.VideoCapture(video_file)
    frame_interval = 1000.0 / frame_rate
    last_time = -frame_interval

    total = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))
    processed = 0

    while cap.isOpened():
        ok, frame = cap.read()
        if not ok:
            break
        ms = int(cap.get(cv2.CAP_PROP_POS_MSEC))
        if ms - last_time >= frame_interval:
            last_time = ms
            frame = resize_cover(frame, target_size)
            _, buf = cv2.imencode(".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), jpeg_quality])
            frames.append((ms, buf.tobytes()))
        processed += 1
        if processed % 100 == 0:
            print(f"  {processed}/{total} frames...")

    cap.release()
    print(f"  Extracted {len(frames)} frames from {total} total")
    return frames


VALID_EXTENSIONS = {".mp4", ".avi", ".mkv", ".mov", ".wmv", ".flv", ".webm"}


def process_videos(video_path, target_size=(240, 240), sample_rate=16000, frame_rate=15):
    """Process all video files in directory, caching results."""
    os.makedirs("cache", exist_ok=True)

    files = sorted(f for f in os.listdir(video_path)
                   if os.path.splitext(f)[1].lower() in VALID_EXTENSIONS)

    video_data = []
    for f in files:
        full_path = os.path.join(video_path, f)
        h = hashlib.sha256(f.encode()).hexdigest()
        cache_file = f"cache/{h}.pkl.gz"

        if os.path.exists(cache_file):
            print(f"Loading cached: {f}")
            with gzip.open(cache_file, "rb") as cf:
                data = pickle.load(cf)
                video_data.append((data["audio"], data["frames"], f))
        else:
            print(f"Processing: {f}")
            audio = extract_audio_pcm_u8(full_path, sample_rate)
            frames = extract_video_frames(full_path, target_size, frame_rate)
            with gzip.open(cache_file, "wb") as cf:
                pickle.dump({"audio": audio, "frames": frames}, cf)
            video_data.append((audio, frames, f))

    print(f"Loaded {len(video_data)} videos")
    return video_data
