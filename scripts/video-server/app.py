from flask import Flask, Response, jsonify, render_template_string, request
from video_processor import process_videos
import os

app = Flask(__name__)

FRAME_SIZE = (240, 240)
SAMPLE_RATE = 16000
FRAME_RATE = 15

# Ensure working directory is the script's directory
import os
os.chdir(os.path.dirname(os.path.abspath(__file__)))

video_data = process_videos("movies", FRAME_SIZE, SAMPLE_RATE, FRAME_RATE)

# ─── Optional: live screen capture ─────────────────────────────
screen_capture = None
SCREEN_CH = -1

if os.environ.get("ENABLE_SCREEN", "0") == "1":
    try:
        from screen_capture import ScreenCapture, MSS_AVAILABLE
        if MSS_AVAILABLE:
            screen_capture = ScreenCapture(FRAME_SIZE, FRAME_RATE, jpeg_quality=90, crop_mode='crop', sharpen=2)
            screen_capture.start()
            SCREEN_CH = len(video_data)
            print(f"Screen capture enabled as channel {SCREEN_CH}")
    except Exception as e:
        print(f"Screen capture not available: {e}")

# ─── External stream (YouTube / TikTok / ...) ───────────────────
external_stream = None
EXTERNAL_CH = -1

try:
    from external_stream import ExternalStream
    external_stream = ExternalStream(FRAME_SIZE, FRAME_RATE, SAMPLE_RATE)
    EXTERNAL_CH = len(video_data) + (1 if screen_capture else 0)
    print(f"External stream enabled as channel {EXTERNAL_CH}")
except Exception as e:
    print(f"External stream not available: {e}")

# ─── API endpoints (compatible with esp32-tv protocol) ──────────

@app.route('/channel_info')
def channel_info():
    """Return list of channels with metadata."""
    info = []
    for audio, frames, name in video_data:
        info.append({
            "name": name,
            "type": "video",
            "audio_length": len(audio),
            "frame_count": len(frames),
            "duration_ms": frames[-1][0] if frames else 0
        })
    if screen_capture:
        info.append({
            "name": "Desktop Screen",
            "type": "screen",
            "audio_length": 0,
            "frame_count": FRAME_RATE * 86400,
            "duration_ms": 86400 * 1000
        })
    if external_stream is not None:
        external_stream.sync()   # cập nhật epoch: ESP32 pos=0 = vị trí audio hiện tại
        info.append({
            "name": "External Stream",
            "type": "external",
            "audio_length": external_stream.get_audio_length(),
            "frame_count": FRAME_RATE * 86400,
            "duration_ms": 86400 * 1000
        })
    return jsonify(info)


@app.route('/audio/<int:ch>/<int:start>/<int:length>')
def get_audio(ch, start, length):
    """Return raw PCM u8 audio chunk."""
    if external_stream and ch == EXTERNAL_CH:
        return Response(external_stream.get_audio(start, length), mimetype='audio/x-raw')
    if not video_data:
        return Response(b'', mimetype='audio/x-raw')
    audio, frames, name = video_data[ch % len(video_data)]
    end = min(start + length, len(audio))
    start = min(start, end)
    if start >= end:
        return Response(b'', mimetype='audio/x-raw')
    return Response(audio[start:end], mimetype='audio/x-raw')


@app.route('/frame/<int:ch>/<int:ms>')
def get_frame(ch, ms):
    """Return JPEG frame closest to given millisecond timestamp."""
    # Live screen channel — ignore ms, return latest capture
    if screen_capture and ch == SCREEN_CH:
        frame = screen_capture.get_frame()
        if frame:
            return Response(frame, mimetype='image/jpeg')
        return Response(b'', mimetype='image/jpeg', status=503)

    # External stream channel
    if external_stream and ch == EXTERNAL_CH:
        frame = external_stream.get_frame()
        if frame:
            return Response(frame, mimetype='image/jpeg')
        return Response(b'', mimetype='image/jpeg', status=503)

    if not video_data:
        return Response(b'', mimetype='image/jpeg')
    audio, frames, name = video_data[ch % len(video_data)]
    if not frames:
        return Response(b'', mimetype='image/jpeg')
    # Binary search for closest frame
    lo, hi = 0, len(frames) - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        if frames[mid][0] == ms:
            return Response(frames[mid][1], mimetype='image/jpeg')
        elif frames[mid][0] < ms:
            lo = mid + 1
        else:
            hi = mid - 1
    idx = max(0, min(lo, len(frames) - 1))
    return Response(frames[idx][1], mimetype='image/jpeg')

# ─── Screen capture live config API ─────────────────────────────

@app.route('/screen/config', methods=['GET'])
def screen_config_get():
    if not screen_capture:
        return jsonify({'error': 'Screen capture not enabled'}), 404
    return jsonify(screen_capture.get_config())

@app.route('/screen/config', methods=['POST'])
def screen_config_post():
    if not screen_capture:
        return jsonify({'error': 'Screen capture not enabled'}), 404
    data = request.get_json(force=True, silent=True) or {}
    screen_capture.update_config(
        fps=data.get('fps'),
        jpeg_quality=data.get('jpeg_quality'),
        crop_mode=data.get('crop_mode'),
        sharpen=data.get('sharpen'),
    )
    return jsonify(screen_capture.get_config())

# ─── External stream API ─────────────────────────────────────────

@app.route('/external/set_url', methods=['POST'])
def external_set_url():
    if external_stream is None:
        return jsonify({'error': 'External stream not available'}), 404
    data = request.get_json(force=True, silent=True) or {}
    url = data.get('url', '').strip()
    if not url:
        return jsonify({'error': 'url required'}), 400
    external_stream.set_url(url)
    return jsonify({'ok': True, 'url': url})

@app.route('/external/stop', methods=['POST'])
def external_stop():
    if external_stream is None:
        return jsonify({'error': 'External stream not available'}), 404
    external_stream.stop()
    return jsonify({'ok': True})

@app.route('/external/status')
def external_status():
    if external_stream is None:
        return jsonify({'error': 'External stream not available'}), 404
    return jsonify(external_stream.get_status())

@app.route('/external/config', methods=['GET'])
def external_config_get():
    if external_stream is None:
        return jsonify({'error': 'External stream not available'}), 404
    return jsonify(external_stream.get_config())

@app.route('/external/config', methods=['POST'])
def external_config_post():
    if external_stream is None:
        return jsonify({'error': 'External stream not available'}), 404
    data = request.get_json(force=True, silent=True) or {}
    external_stream.update_config(
        fps=data.get('fps'),
        jpeg_quality=data.get('jpeg_quality'),
        crop_mode=data.get('crop_mode'),
        sharpen=data.get('sharpen'),
    )
    return jsonify(external_stream.get_config())

# ─── Web UI for preview ────────────────────────────────────────

WEB_UI = """
<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>MiniTV Video Server</title>
<style>
  body { background: #1a1a2e; color: #eee; font-family: Arial, sans-serif; text-align: center; margin: 0; padding: 20px; }
  h1 { color: #e94560; }
  .channels { display: flex; flex-wrap: wrap; justify-content: center; gap: 20px; margin-top: 20px; }
  .channel { background: #16213e; border-radius: 12px; padding: 16px; width: 280px; }
  .channel h3 { color: #e94560; margin: 0 0 10px; font-size: 14px; word-break: break-all; }
  .preview { width: 240px; height: 240px; background: #000; margin: 0 auto; border-radius: 8px; }
  .preview img { width: 240px; height: 240px; border-radius: 8px; }
  .controls { margin-top: 10px; display: flex; gap: 8px; justify-content: center; }
  .controls button { background: #0f3460; color: #fff; border: none; padding: 8px 16px; border-radius: 6px; cursor: pointer; font-size: 13px; }
  .controls button:hover { background: #e94560; }
  .controls button.active { background: #e94560; }
  .info { color: #888; font-size: 12px; margin-top: 8px; }
  .status { background: #0f3460; display: inline-block; padding: 8px 20px; border-radius: 20px; margin: 10px 0; font-size: 14px; }
  .live-badge { background: #e94560; color: #fff; padding: 2px 8px; border-radius: 4px; font-size: 11px; font-weight: bold; }
  /* ── Screen controls panel ── */
  .sc-panel { margin-top: 12px; background: #0a1628; border-radius: 8px; padding: 12px; text-align: left; }
  .sc-panel h4 { color: #e94560; margin: 0 0 10px; font-size: 11px; text-transform: uppercase; letter-spacing: 1px; }
  .ctrl-row { display: flex; align-items: center; gap: 8px; margin-bottom: 8px; }
  .ctrl-label { color: #aaa; font-size: 11px; width: 72px; flex-shrink: 0; }
  .ctrl-row input[type=range] { flex: 1; accent-color: #e94560; cursor: pointer; }
  .ctrl-val { color: #e94560; font-size: 11px; width: 40px; text-align: right; flex-shrink: 0; }
  .seg-btn { flex: 1; padding: 5px 0; font-size: 11px; border-radius: 4px; cursor: pointer; border: 1px solid #0f3460; background: #0f3460; color: #aaa; transition: all .15s; }
  .seg-btn.sel { background: #e94560; border-color: #e94560; color: #fff; }
  .apply-btn { width: 100%; margin-top: 6px; padding: 7px; background: #e94560; color: #fff; border: none; border-radius: 6px; cursor: pointer; font-size: 12px; font-weight: bold; }
  .apply-btn:hover { background: #c73652; }
  .apply-status { font-size: 11px; color: #4caf50; margin-top: 4px; height: 14px; text-align: center; }
  /* ── External stream panel ── */
  .ext-panel { margin-top: 12px; background: #0a1628; border-radius: 8px; padding: 12px; text-align: left; }
  .ext-panel h4 { color: #e94560; margin: 0 0 10px; font-size: 11px; text-transform: uppercase; letter-spacing: 1px; }
  .url-row { display: flex; gap: 6px; }
  .url-row input { flex: 1; background: #16213e; border: 1px solid #0f3460; color: #eee; padding: 6px 8px; border-radius: 5px; font-size: 11px; min-width: 0; }
  .url-row input:focus { outline: none; border-color: #e94560; }
  .url-row button { background: #e94560; color: #fff; border: none; padding: 6px 10px; border-radius: 5px; cursor: pointer; font-size: 11px; white-space: nowrap; }
  .url-row button:hover { background: #c73652; }
  .ext-status { margin-top: 8px; font-size: 11px; color: #aaa; min-height: 14px; }
  .ext-status.ok  { color: #4caf50; }
  .ext-status.err { color: #ff5252; }
  .stop-btn { margin-top: 6px; width: 100%; padding: 5px; background: #1a1a2e; color: #888; border: 1px solid #333; border-radius: 5px; cursor: pointer; font-size: 11px; }
  .stop-btn:hover { background: #333; color: #eee; }
</style>
</head>
<body>
<h1>&#x1F4FA; MiniTV Video Server</h1>
<div class="status" id="status">Loading...</div>
<div class="channels" id="channels"></div>
<script>
let players = {};
let screenCfg = {fps:15, jpeg_quality:90, crop_mode:'crop', sharpen:2};
let extCfg    = {fps:15, jpeg_quality:90, crop_mode:'crop', sharpen:2};
let extPollTimer = null;
let extChIdx = -1;
fetch('/screen/config').then(r=>r.ok?r.json():null).then(c=>{if(c) screenCfg=c});
fetch('/external/config').then(r=>r.ok?r.json():null).then(c=>{if(c) extCfg=c});

fetch('/channel_info').then(r=>r.json()).then(info => {
    document.getElementById('status').textContent = info.length + ' channel(s) loaded | 240\u00d7240 | PCM u8 16kHz';
    const container = document.getElementById('channels');
    info.forEach((ch, i) => {
        const div = document.createElement('div');
        div.className = 'channel';
        const isScreen   = ch.type === 'screen';
        const isExternal = ch.type === 'external';
        const isLive     = isScreen || isExternal;
        if (isExternal) extChIdx = i;

        const dur   = isLive ? 'LIVE' : (ch.duration_ms / 1000).toFixed(1) + 's';
        const badge = isLive ? '<span class="live-badge">LIVE</span> ' : '';

        // ── Screen controls panel ──
        const scr = screenCfg;
        const shNames = ['Off','Soft','Med','Strong'];
        const screenPanel = isScreen ? `
        <div class="sc-panel">
          <h4>&#x2699; Live Controls</h4>
          <div class="ctrl-row">
            <span class="ctrl-label">FPS</span>
            <input type="range" id="sc_fps" min="1" max="30" step="1" value="${scr.fps}"
              oninput="document.getElementById('sc_fps_v').textContent=this.value">
            <span class="ctrl-val" id="sc_fps_v">${scr.fps}</span>
          </div>
          <div class="ctrl-row">
            <span class="ctrl-label">Quality</span>
            <input type="range" id="sc_q" min="30" max="100" step="5" value="${scr.jpeg_quality}"
              oninput="document.getElementById('sc_q_v').textContent=this.value">
            <span class="ctrl-val" id="sc_q_v">${scr.jpeg_quality}</span>
          </div>
          <div class="ctrl-row">
            <span class="ctrl-label">Sharpen</span>
            <input type="range" id="sc_sh" min="0" max="3" step="1" value="${scr.sharpen}"
              oninput="document.getElementById('sc_sh_v').textContent=['Off','Soft','Med','Strong'][this.value]">
            <span class="ctrl-val" id="sc_sh_v">${shNames[scr.sharpen]}</span>
          </div>
          <div class="ctrl-row">
            <span class="ctrl-label">Aspect</span>
            <button class="seg-btn ${scr.crop_mode==='crop'?'sel':''}" id="sc_crop" onclick="setMode('crop')">Center Crop</button>
            <button class="seg-btn ${scr.crop_mode==='letterbox'?'sel':''}" id="sc_lbx" onclick="setMode('letterbox')">Full Screen</button>
          </div>
          <button class="apply-btn" onclick="applyConfig()">&#x25B6; Apply</button>
          <div class="apply-status" id="sc_status"></div>
        </div>` : '';

        // ── External stream panel ──
        const extPanel = isExternal ? `
        <div class="ext-panel">
          <h4>&#x1F517; External Stream (YouTube / TikTok / ...)</h4>
          <div class="url-row">
            <input type="text" id="ext_url_input" placeholder="YouTube / TikTok / ... URL">
            <button onclick="loadExternal()">&#x25B6; Load</button>
          </div>
          <div class="ext-status" id="ext_status">Idle — nh\u1eadp URL \u0111\u1ec3 b\u1eaft \u0111\u1ea7u</div>
          <button class="stop-btn" onclick="stopExternal()">&#x23F9; Stop</button>
          <div class="sc-panel" style="margin-top:10px">
            <h4>&#x2699; Stream Controls</h4>
            <div class="ctrl-row">
              <span class="ctrl-label">FPS</span>
              <input type="range" id="ext_fps" min="1" max="30" step="1" value="${extCfg.fps}"
                oninput="document.getElementById('ext_fps_v').textContent=this.value">
              <span class="ctrl-val" id="ext_fps_v">${extCfg.fps}</span>
            </div>
            <div class="ctrl-row">
              <span class="ctrl-label">Quality</span>
              <input type="range" id="ext_q" min="30" max="100" step="5" value="${extCfg.jpeg_quality}"
                oninput="document.getElementById('ext_q_v').textContent=this.value">
              <span class="ctrl-val" id="ext_q_v">${extCfg.jpeg_quality}</span>
            </div>
            <div class="ctrl-row">
              <span class="ctrl-label">Sharpen</span>
              <input type="range" id="ext_sh" min="0" max="3" step="1" value="${extCfg.sharpen}"
                oninput="document.getElementById('ext_sh_v').textContent=['Off','Soft','Med','Strong'][this.value]">
              <span class="ctrl-val" id="ext_sh_v">${['Off','Soft','Med','Strong'][extCfg.sharpen]}</span>
            </div>
            <div class="ctrl-row">
              <span class="ctrl-label">Aspect</span>
              <button class="seg-btn ${extCfg.crop_mode==='crop'?'sel':''}" id="ext_crop" onclick="setExtMode('crop')">Center Crop</button>
              <button class="seg-btn ${extCfg.crop_mode==='letterbox'?'sel':''}" id="ext_lbx" onclick="setExtMode('letterbox')">Full Frame</button>
            </div>
            <button class="apply-btn" onclick="applyExtConfig()">&#x25B6; Apply</button>
            <div class="apply-status" id="ext_cfg_status"></div>
          </div>
        </div>` : '';

        div.innerHTML = `
            <h3>${badge}${ch.name}</h3>
            <div class="preview"><img id="preview_${i}" src="/frame/${i}/0"></div>
            <div class="controls">
                <button onclick="togglePlay(${i}, ${isLive}, ${isExternal})" id="btn_${i}">&#x25B6; Play</button>
                ${isLive ? '' : '<button onclick="seekTo('+i+', 0)">&#x23EE; Reset</button>'}
            </div>
            <div class="info">${isLive ? (isExternal ? 'YouTube / TikTok / ... với âm thanh' : 'Live desktop stream') : ch.frame_count + ' frames | ' + dur + ' | ' + (ch.audio_length/1024).toFixed(0) + 'KB audio'}</div>
            ${screenPanel}${extPanel}
        `;
        container.appendChild(div);
        players[i] = { playing: false, ms: 0, duration: ch.duration_ms, interval: null, isLive, isExternal };
    });

    // Auto-poll external status if channel exists
    if (extChIdx >= 0) pollExtStatus();
});

// ── Playback ───────────────────────────────────────────────────
function togglePlay(i, isLive, isExternal) {
    const p = players[i];
    if (p.playing) {
        p.playing = false;
        if (p.interval) { clearInterval(p.interval); p.interval = null; }
        p._chainActive = false;
        document.getElementById('btn_' + i).innerHTML = '&#x25B6; Play';
        document.getElementById('btn_' + i).classList.remove('active');
    } else {
        p.playing = true;
        document.getElementById('btn_' + i).innerHTML = '&#x23F8; Pause';
        document.getElementById('btn_' + i).classList.add('active');
        if (isLive) {
            // Request-chain: chờ frame load xong → delay đúng interval → request tiếp
            p._chainActive = true;
            chainNextFrame(i, isExternal);
        } else {
            const frameMs = 1000 / 15;
            p.interval = setInterval(() => {
                p.ms += frameMs;
                if (p.ms > p.duration) { p.ms = 0; }
                document.getElementById('preview_' + i).src = '/frame/' + i + '/' + Math.round(p.ms);
            }, frameMs);
        }
    }
}

function chainNextFrame(i, isExternal) {
    const p = players[i];
    if (!p || !p._chainActive) return;
    const fps = isExternal ? extCfg.fps : screenCfg.fps;
    const interval = 1000 / fps;
    const t0 = performance.now();
    const img = document.getElementById('preview_' + i);
    const url = '/frame/' + i + '/0?t=' + Date.now();
    const tmp = new Image();
    tmp.onload = tmp.onerror = function() {
        if (!p._chainActive) return;
        img.src = tmp.src;
        const elapsed = performance.now() - t0;
        const delay = Math.max(0, interval - elapsed);
        setTimeout(() => chainNextFrame(i, isExternal), delay);
    };
    tmp.src = url;
}

function seekTo(i, ms) {
    players[i].ms = ms;
    document.getElementById('preview_' + i).src = '/frame/' + i + '/' + ms;
}

// ── Screen controls ────────────────────────────────────────────
function setMode(mode) {
    screenCfg.crop_mode = mode;
    document.getElementById('sc_crop').classList.toggle('sel', mode === 'crop');
    document.getElementById('sc_lbx').classList.toggle('sel', mode === 'letterbox');
}

function applyConfig() {
    const cfg = {
        fps:          parseInt(document.getElementById('sc_fps').value),
        jpeg_quality: parseInt(document.getElementById('sc_q').value),
        crop_mode:    screenCfg.crop_mode,
        sharpen:      parseInt(document.getElementById('sc_sh').value),
    };
    fetch('/screen/config', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify(cfg)
    }).then(r => r.json()).then(resp => {
        screenCfg = resp;
        document.getElementById('sc_status').textContent = '\\u2713 Applied';
        // Chain restarts automatically with new fps from screenCfg
        setTimeout(() => { document.getElementById('sc_status').textContent = ''; }, 2000);
    }).catch(() => {
        document.getElementById('sc_status').textContent = 'Error: server not available';
    });
}

// ── External stream controls ───────────────────────────────────
function loadExternal() {
    const url = document.getElementById('ext_url_input').value.trim();
    if (!url) return;
    setExtStatus('Đang xử lý URL...', '');
    fetch('/external/set_url', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({url})
    }).then(r => r.json()).then(() => {
        if (extPollTimer) clearInterval(extPollTimer);
        extPollTimer = setInterval(pollExtStatus, 1500);
    }).catch(e => setExtStatus('Lỗi: ' + e, 'err'));
}

function stopExternal() {
    if (extPollTimer) { clearInterval(extPollTimer); extPollTimer = null; }
    // Stop playback
    if (extChIdx >= 0 && players[extChIdx] && players[extChIdx].playing) {
        togglePlay(extChIdx, true, true);
    }
    fetch('/external/stop', {method:'POST'}).then(() => setExtStatus('Đã dừng', ''));
}

function pollExtStatus() {
    fetch('/external/status').then(r => r.json()).then(s => {
        const cls = s.status === 'streaming' ? 'ok' : (s.status === 'error' ? 'err' : '');
        const msg = {
            idle:       'Idle — nhập URL để bắt đầu',
            resolving:  '&#x23F3; Đang lấy URL stream...',
            streaming:  '&#x25CF; Đang stream',
            ended:      'Stream kết thúc',
            error:      '&#x26A0; Lỗi: ' + (s.error || 'unknown'),
        }[s.status] || s.status;
        setExtStatus(msg, cls);

        if (s.status === 'streaming') {
            if (extPollTimer) { clearInterval(extPollTimer); extPollTimer = null; }
            // Auto-start preview if not playing
            if (extChIdx >= 0 && players[extChIdx] && !players[extChIdx].playing) {
                togglePlay(extChIdx, true, true);
            }
        } else if (s.status === 'error' || s.status === 'ended' || s.status === 'idle') {
            if (extPollTimer) { clearInterval(extPollTimer); extPollTimer = null; }
        }
    }).catch(() => {});
}

function setExtMode(mode) {
    extCfg.crop_mode = mode;
    document.getElementById('ext_crop').classList.toggle('sel', mode === 'crop');
    document.getElementById('ext_lbx').classList.toggle('sel', mode === 'letterbox');
}

function applyExtConfig() {
    const cfg = {
        fps:          parseInt(document.getElementById('ext_fps').value),
        jpeg_quality: parseInt(document.getElementById('ext_q').value),
        sharpen:      parseInt(document.getElementById('ext_sh').value),
        crop_mode:    extCfg.crop_mode,
    };
    fetch('/external/config', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify(cfg)
    }).then(r => r.json()).then(resp => {
        extCfg = resp;
        document.getElementById('ext_cfg_status').textContent = '\\u2713 Applied';
        // Chain automatically picks up new fps from extCfg
        setTimeout(() => { document.getElementById('ext_cfg_status').textContent = ''; }, 2000);
    }).catch(() => {
        document.getElementById('ext_cfg_status').textContent = 'Error';
    });
}

function setExtStatus(msg, cls) {
    const el = document.getElementById('ext_status');
    if (!el) return;
    el.innerHTML = msg;
    el.className = 'ext-status' + (cls ? ' ' + cls : '');
}
</script>
</body>
</html>
"""

@app.route('/')
def index():
    return render_template_string(WEB_UI)


if __name__ == '__main__':
    app.run(host='0.0.0.0', port=8888, threaded=True)
