#pragma once
#include <esp_http_server.h>

/** Register GET /telegram and POST /api/telegram/config routes. */
void RegisterTelegramRoutes(httpd_handle_t server);

// ─── Inline HTML page ────────────────────────────────────────────────────────
static const char TELEGRAM_PAGE_HTML[] = R"HTML(
<!DOCTYPE html>
<html lang="vi">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no">
<title>Telegram Config</title>
<style>
*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}
body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,Arial,sans-serif;
  background:linear-gradient(135deg,#0088cc 0%,#005f8a 100%);
  min-height:100vh;padding:16px;display:flex;flex-direction:column;align-items:center}
h1{color:#fff;font-size:1.3rem;margin:16px 0 20px;text-align:center}
.icon{font-size:2.5rem;display:block;text-align:center;margin-top:8px}
.card{background:#fff;border-radius:16px;padding:20px;width:100%;max-width:420px;box-shadow:0 8px 32px rgba(0,0,0,.2)}
label{display:block;font-size:.8rem;font-weight:600;color:#555;margin-bottom:4px;margin-top:14px}
input{width:100%;padding:10px 12px;border:1.5px solid #ddd;border-radius:8px;font-size:.95rem;outline:none;transition:border .2s}
input:focus{border-color:#0088cc}
.hint{font-size:.75rem;color:#888;margin-top:4px}
.btn{display:block;width:100%;margin-top:20px;padding:12px;background:#0088cc;color:#fff;
  border:none;border-radius:10px;font-size:1rem;font-weight:600;cursor:pointer;transition:background .2s}
.btn:active{background:#006fa8}
.btn-test{background:#28a745;margin-top:10px}
.btn-test:active{background:#1e7e34}
#status{margin-top:14px;padding:10px 14px;border-radius:8px;font-size:.85rem;display:none;text-align:center}
.ok{background:#d4edda;color:#155724}.err{background:#f8d7da;color:#721c24}
</style>
</head>
<body>
<span class="icon">✈️</span>
<h1>Cấu hình Telegram</h1>
<div class="card">
  <label>Bot Token</label>
  <input id="token" type="text" placeholder="1234567890:AAEXXX..." autocomplete="off" autocorrect="off" spellcheck="false">
  <div class="hint">Lấy từ @BotFather trên Telegram</div>

  <label>Chat ID</label>
  <input id="chat_id" type="text" placeholder="5934613587" inputmode="numeric">
  <div class="hint">Nhắn /start cho @userinfobot để lấy ID của bạn</div>

  <button class="btn" onclick="save()">💾 Lưu cấu hình</button>
  <button class="btn btn-test" onclick="testSend()">📨 Gửi tin nhắn thử</button>
  <div id="status"></div>
</div>

<script>
async function loadConfig() {
  try {
    const r = await fetch('/api/telegram/config');
    const d = await r.json();
    if (d.token)   document.getElementById('token').value   = d.token;
    if (d.chat_id) document.getElementById('chat_id').value = d.chat_id;
  } catch(e) {}
}

function showStatus(msg, ok) {
  const el = document.getElementById('status');
  el.textContent = msg;
  el.className = ok ? 'ok' : 'err';
  el.style.display = 'block';
  setTimeout(() => el.style.display='none', 4000);
}

async function save() {
  const token   = document.getElementById('token').value.trim();
  const chat_id = document.getElementById('chat_id').value.trim();
  if (!token || !chat_id) { showStatus('Vui lòng điền đầy đủ thông tin', false); return; }
  try {
    const r = await fetch('/api/telegram/config', {
      method:'POST',
      headers:{'Content-Type':'application/json'},
      body: JSON.stringify({token, chat_id})
    });
    const d = await r.json();
    showStatus(d.message || (d.ok ? 'Đã lưu thành công ✓' : 'Lỗi'), d.ok);
  } catch(e) { showStatus('Lỗi kết nối: ' + e.message, false); }
}

async function testSend() {
  const token   = document.getElementById('token').value.trim();
  const chat_id = document.getElementById('chat_id').value.trim();
  if (!token || !chat_id) { showStatus('Hãy điền token và chat_id trước', false); return; }
  showStatus('Đang gửi...', true);
  try {
    const r = await fetch('/api/telegram/test', {
      method:'POST',
      headers:{'Content-Type':'application/json'},
      body: JSON.stringify({token, chat_id})
    });
    const d = await r.json();
    showStatus(d.message || (d.ok ? 'Gửi thành công ✓' : 'Thất bại'), d.ok);
  } catch(e) { showStatus('Lỗi: ' + e.message, false); }
}

loadConfig();
</script>
</body>
</html>
)HTML";
