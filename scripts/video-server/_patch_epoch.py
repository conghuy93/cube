"""Patch external_stream.py to add audio epoch sync fix."""
import sys

path = r'f:\code\anhyninoki-b8~\anhyninoki-\scripts\video-server\external_stream.py'
with open(path, encoding='utf-8') as f:
    src = f.read()

original_len = len(src)

# ------------------------------------------------------------------
# 1. Add _audio_epoch field in __init__ after _audio_written = 0
# ------------------------------------------------------------------
MARKER1 = '        self._audio_written = 0\n\n        self._url'
if MARKER1 in src:
    src = src.replace(
        MARKER1,
        '        self._audio_written = 0\n'
        '        self._audio_epoch   = 0   # offset: ESP32 pos=0 -> vi tri nay trong buffer\n'
        '\n        self._url',
        1
    )
    print('[1] _audio_epoch in __init__: OK')
elif '_audio_epoch' in src:
    print('[1] _audio_epoch already exists in __init__ (skipped)')
else:
    print('[1] ERROR: marker not found')
    sys.exit(1)

# ------------------------------------------------------------------
# 2. Reset _audio_epoch in set_url
# ------------------------------------------------------------------
MARKER2 = '        self._audio_written = 0\n        self._frame         = None\n        self._running       = True'
if MARKER2 in src:
    src = src.replace(
        MARKER2,
        '        self._audio_written = 0\n'
        '        self._audio_epoch   = 0\n'
        '        self._frame         = None\n'
        '        self._running       = True',
        1
    )
    print('[2] _audio_epoch reset in set_url: OK')
elif src.count('self._audio_epoch   = 0') >= 2 or src.count('self._audio_epoch = 0') >= 2:
    print('[2] already reset in set_url (skipped)')
else:
    print('[2] ERROR: marker not found')

# ------------------------------------------------------------------
# 3. Replace get_audio, get_audio_length, add sync()
# ------------------------------------------------------------------
OLD_BLOCK = (
    '    def get_audio(self, start: int, length: int) -> bytes:\n'
    '        with self._audio_lock:\n'
    '            buf_start = self._audio_written - len(self._audio_buf)\n'
    "            if start + length <= buf_start or start >= self._audio_written:\n"
    "                return b''\n"
    '            lo = max(0, start - buf_start)\n'
    '            hi = min(len(self._audio_buf), start + length - buf_start)\n'
    '            return bytes(self._audio_buf[lo:hi])\n'
    '\n'
    '    def get_audio_length(self) -> int:\n'
    '        with self._audio_lock:\n'
    '            return self._audio_written\n'
    '\n'
    '    def get_status(self) -> dict:'
)

NEW_BLOCK = (
    '    def get_audio(self, start: int, length: int) -> bytes:\n'
    '        actual_start = start + self._audio_epoch\n'
    '        with self._audio_lock:\n'
    '            buf_start = self._audio_written - len(self._audio_buf)\n'
    '            if actual_start + length <= buf_start or actual_start >= self._audio_written:\n'
    "                return b''\n"
    '            lo = max(0, actual_start - buf_start)\n'
    '            hi = min(len(self._audio_buf), actual_start + length - buf_start)\n'
    '            return bytes(self._audio_buf[lo:hi])\n'
    '\n'
    '    def get_audio_length(self) -> int:\n'
    '        return 24 * 3600 * self.sample_rate  # 24h, ESP32 khong loop audio\n'
    '\n'
    '    def sync(self):\n'
    '        """Goi khi ESP32 query /channel_info truoc Play.\n'
    '        Dat epoch = vi tri audio hien tai -> pos=0 cua ESP32 khop voi live edge.\n'
    '        Fix lech A/V khi re-enter.\n'
    '        """\n'
    '        with self._audio_lock:\n'
    '            self._audio_epoch = self._audio_written\n'
    '\n'
    '    def get_status(self) -> dict:'
)

if OLD_BLOCK in src:
    src = src.replace(OLD_BLOCK, NEW_BLOCK, 1)
    print('[3] get_audio/get_audio_length/sync: OK')
elif 'def sync(self)' in src:
    print('[3] sync() already exists (skipped)')
else:
    # Try without the sync already patched
    print('[3] ERROR: OLD_BLOCK not found, showing get_audio area:')
    idx = src.find('def get_audio')
    print(repr(src[idx:idx+400]))
    sys.exit(1)

# ------------------------------------------------------------------
# Save
# ------------------------------------------------------------------
if len(src) == original_len and '_audio_epoch' not in src:
    print('ERROR: nothing changed')
    sys.exit(1)

with open(path, 'w', encoding='utf-8') as f:
    f.write(src)
print(f'Saved ({len(src)} bytes, was {original_len})')
