/*
 * Otto Ninja Robot - ESP-IDF Version
 * Web Server Implementation
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include <math.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "webserver.h"
#include <cJSON.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "stream_player_c.h"
#include "mp3_player_c.h"

// Forward declarations for radio player C interface
void RadioPlayer_Init(void* audio_codec);
void RadioPlayer_Deinit(void);
int  RadioPlayer_PlayStation(int index);
void RadioPlayer_Stop(void);
void RadioPlayer_Next(void);
void RadioPlayer_Previous(void);
int  RadioPlayer_GetState(void);
int  RadioPlayer_GetCurrentStation(void);
const char* RadioPlayer_GetStationName(int index);
const char* RadioPlayer_GetStationDesc(int index);
int  RadioPlayer_GetStationCount(void);
void RadioPlayer_SetVolumeGain(float gain);
float RadioPlayer_GetVolumeGain(void);

// Radio states (must match RadioState enum in radio_player.h)
#define RADIO_STOPPED 0
#define RADIO_CONNECTING 1
#define RADIO_BUFFERING 2
#define RADIO_PLAYING 3
#define RADIO_ERROR 4

static const char *TAG = "webserver";

// Timing for auto-save
static uint32_t last_setting_change = 0;
static bool settings_changed = false;
#define SAVE_DELAY_MS 1000

// HTML Web UI (embedded)
static const char html_content[] = 
"<!DOCTYPE html>"
"<html>"
"<head>"
"<meta charset=\"UTF-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1.0,maximum-scale=1.0,user-scalable=no\">"
"<title>Otto Ninja Control</title>"
"<style>"
"*{margin:0;padding:0;box-sizing:border-box;-webkit-tap-highlight-color:transparent}"
"body{font-family:Arial,sans-serif;background:#2c3e50;color:#ecf0f1;padding:10px;text-align:center;min-height:100vh;display:flex;flex-direction:column;justify-content:flex-start;overflow-x:hidden}"
"h1{margin:8px 0 8px;font-size:1.3em}"
".tabs{display:flex;gap:5px;max-width:400px;margin:0 auto 8px auto}"
".tab{flex:1;padding:10px;font-size:0.95em;font-weight:bold;border:none;border-radius:8px 8px 0 0;cursor:pointer;color:white;background:#34495e}"
".tab.active{background:#3498db}"
".tab-content{display:none}"
".tab-content.active{display:block}"
".buttons{display:grid;grid-template-columns:1fr 1fr;gap:6px;max-width:400px;margin:8px auto;padding:0 10px}"
".btn{padding:10px 8px;font-size:0.85em;font-weight:bold;border:none;border-radius:8px;cursor:pointer;color:white;touch-action:manipulation;min-height:40px}"
".btn-walk{background:#27ae60;transition:all 0.15s}"
".btn-walk.active{background:#1e8449;box-shadow:0 0 12px #27ae60,inset 0 0 6px rgba(255,255,255,0.2);transform:scale(1.05)}"
".btn-roll{background:#e67e22;transition:all 0.15s}"
".btn-roll.active{background:#d35400;box-shadow:0 0 12px #e67e22,inset 0 0 6px rgba(255,255,255,0.2);transform:scale(1.05)}"
".btn-left{background:#3498db}"
".btn-right{background:#9b59b6}"
".values{margin:5px;font-family:monospace;font-size:0.8em;padding:5px;background:#34495e;border-radius:6px;display:inline-block}"
".calibration{max-width:500px;margin:10px auto;background:#34495e;padding:10px;border-radius:8px;max-height:60vh;overflow-y:auto}"
".calibration h2{font-size:0.95em;margin-bottom:6px;color:#3498db;border-bottom:2px solid #2c3e50;padding-bottom:5px}"
".cal-section{margin-bottom:10px}"
".cal-section h3{font-size:0.85em;margin-bottom:5px;color:#e67e22}"
".cal-item{margin-bottom:6px}"
".cal-item label{display:block;margin-bottom:2px;font-size:0.7em;color:#bdc3c7}"
".cal-row{display:flex;gap:6px;align-items:center}"
".cal-row input[type=\"range\"]{flex:1;height:5px;background:#2c3e50;border-radius:3px;outline:none}"
".cal-row input[type=\"range\"]::-webkit-slider-thumb{-webkit-appearance:none;width:16px;height:16px;background:#3498db;border-radius:50%;cursor:pointer}"
".cal-value{min-width:30px;text-align:center;font-family:monospace;background:#2c3e50;padding:3px;border-radius:4px;font-size:0.7em}"
".btn-apply{width:100%;padding:10px;font-size:0.9em;font-weight:bold;border:none;border-radius:6px;cursor:pointer;background:#27ae60;color:white;margin-top:8px}"
".btn-apply:active{background:#229954}"
".btn.clicked{transform:scale(0.95);opacity:0.7}"
".btn.success{background:#27ae60!important;transition:background 0.2s}"
"@keyframes pulse{0%{transform:scale(1)}50%{transform:scale(0.95)}100%{transform:scale(1)}}"
".btn.running{animation:pulse 0.5s infinite;opacity:0.8}"
".led-mode-btn.active{box-shadow:0 0 10px #fff,inset 0 0 5px rgba(255,255,255,0.3);transform:scale(1.05)}"
".switch{position:relative;display:inline-block;width:50px;height:24px}"
".switch input{opacity:0;width:0;height:0}"
".slider{position:absolute;cursor:pointer;top:0;left:0;right:0;bottom:0;background-color:#c0392b;transition:0.3s;border-radius:24px}"
".slider:before{position:absolute;content:'';height:18px;width:18px;left:3px;bottom:3px;background-color:white;transition:0.3s;border-radius:50%}"
"input:checked+.slider{background-color:#27ae60}"
"input:checked+.slider:before{transform:translateX(26px)}"
"@media(max-width:480px){h1{font-size:1.1em}.btn{font-size:0.8em;padding:8px 6px;min-height:35px}}"
"</style>"
"</head>"
"<body>"
"<h1>&#x1F916; Minizninza</h1>"
"<div class=\"tabs\">"
"<button class=\"tab active\" data-tab=\"1\" onclick=\"switchTab(1)\">&#x1F3AE; Điều Khiển</button>"
"<button class=\"tab\" data-tab=\"2\" onclick=\"switchTab(2)\">⚙️ Cài Đặt</button>"
"<button class=\"tab\" data-tab=\"3\" onclick=\"switchTab(3)\">&#x1F3B5; Nhạc</button>"
"<button class=\"tab\" data-tab=\"4\" onclick=\"switchTab(4)\">&#x1F4C2; SD Card</button>"
"<button class=\"tab\" data-tab=\"9\" onclick=\"switchTab(9)\">&#x1F5BC; Album</button>"
"<button class=\"tab\" data-tab=\"5\" onclick=\"switchTab(5)\">&#x1F4AC; Chat AI</button>"
"<button class=\"tab\" data-tab=\"6\" onclick=\"switchTab(6)\">⏰ Hẹn giờ</button>"
"<button class=\"tab\" data-tab=\"7\" onclick=\"switchTab(7)\">📻 Radio</button>"
"<button class=\"tab\" data-tab=\"10\" onclick=\"switchTab(10)\">&#x1F3AC; Video</button>"
"<button class=\"tab\" data-tab=\"11\" onclick=\"switchTab(11)\">&#x1F50A; &#xC2;m thanh</button>"
#ifdef CONFIG_XIAOZHI_ENABLE_FRIEND_CONNECT
"<button class=\"tab\" onclick=\"window.location.href='/friend'\">🤝 Kết Bạn</button>"
#endif
"<button class=\"tab\" onclick=\"window.location.href='/telegram'\">✈️ Telegram</button>"
"</div>"
"<div id=\"tab1\" class=\"tab-content active\">"
"<div class=\"calibration\" style=\"margin-top:8px;background:#1a2530;border:2px solid #f39c12;padding:10px\">"
"<h2 style=\"color:#f39c12;font-size:0.95em;margin-bottom:8px\">&#x1F9B5; Nh&#xFA;ng Ch&#xE2;n Nh&#x1ECB;p (LL+RL / LL+RF)</h2>"
"<div style=\"background:#2c3e50;padding:10px;border-radius:8px\">"
"<div style=\"display:flex;align-items:center;gap:8px;margin-bottom:10px\">"
"<label style=\"color:#f39c12;font-size:0.75em;white-space:nowrap\">&#x1F504; S&#x1ED1; nh&#x1ECB;p:</label>"
"<select id=\"dipBeatReps\" style=\"flex:1;background:#1a2530;color:#ecf0f1;border:1px solid #f39c12;border-radius:6px;padding:6px;font-size:0.85em\">"
"<option value=\"1\">1 l&#x1EA7;n</option>"
"<option value=\"2\">2 l&#x1EA7;n</option>"
"<option value=\"3\" selected>3 l&#x1EA7;n</option>"
"<option value=\"4\">4 l&#x1EA7;n</option>"
"<option value=\"5\">5 l&#x1EA7;n</option>"
"<option value=\"8\">8 l&#x1EA7;n</option>"
"<option value=\"10\">10 l&#x1EA7;n</option>"
"</select>"
"</div>"
"<button class=\"btn\" style=\"background:#f39c12;width:100%;font-size:0.9em;padding:12px\" id=\"btnDipBeat\">&#x1F9B5; Nh&#xFA;ng Ch&#xE2;n Nh&#x1ECB;p</button>"
"<div style=\"font-size:0.6em;color:#7f8c8d;margin-top:5px;text-align:center\">Nh&#x1ECB;p 1: LL&#x2192;100 RL&#x2192;154 | Nh&#x1ECB;p 2: LL&#x2192;52 RF&#x2192;109 (&#x111;&#x1ED3;ng th&#x1EDD;i)</div>"
"</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:10px;background:#1a2530;border:2px solid #3498db;padding:10px\">"
"<h2 style=\"color:#3498db;font-size:0.95em;margin-bottom:8px\">&#x1F6B6; Walk Combos (Combo bước đi)</h2>"
"<div class=\"buttons\">"
"<button class=\"btn\" style=\"background:#1abc9c;font-size:0.9em;padding:12px\" id=\"btnCombo123\">&#x1F3AF; Combo 1-2-3<br><small style=\"font-size:0.7em;opacity:0.8\">(Tilt R → RF Fwd → Tilt L)</small></button>"
"<button class=\"btn\" style=\"background:#2ecc71;font-size:0.9em;padding:12px\" id=\"btnCombo345\">&#x1F3AF; Combo 3-4-5<br><small style=\"font-size:0.7em;opacity:0.8\">(Tilt L → LF Fwd → Neutral)</small></button>"
"</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:10px;background:#1a2530;border:2px solid #ff5722;padding:10px\">"
"<h2 style=\"color:#ff5722;font-size:0.95em;margin-bottom:8px\">&#x1F3AF; COMBO (Tốc độ xoay chân)</h2>"
"<div style=\"display:flex;gap:10px\">"
"<div style=\"flex:1;background:#2c3e50;padding:8px;border-radius:8px;text-align:center\">"
"<label style=\"color:#ff5722;font-size:0.7em;display:block;margin-bottom:3px\">LF: <span id=\"comboLfSpeedDisp\">1000</span>ms</label>"
"<input type=\"range\" min=\"200\" max=\"3000\" value=\"1000\" id=\"comboLfSpeed\" style=\"width:100%\">"
"<button class=\"btn\" style=\"background:#ff5722;font-size:0.8em;padding:10px;margin-top:5px;width:100%\" id=\"btnCombo1\">&#x1F3AF; COMBO 1</button>"
"</div>"
"<div style=\"flex:1;background:#2c3e50;padding:8px;border-radius:8px;text-align:center\">"
"<label style=\"color:#00bcd4;font-size:0.7em;display:block;margin-bottom:3px\">RF: <span id=\"comboRfSpeedDisp\">1000</span>ms</label>"
"<input type=\"range\" min=\"200\" max=\"3000\" value=\"1000\" id=\"comboRfSpeed\" style=\"width:100%\">"
"<button class=\"btn\" style=\"background:#00bcd4;font-size:0.8em;padding:10px;margin-top:5px;width:100%\" id=\"btnCombo2\">&#x1F3AF; COMBO 2</button>"
"</div>"
"</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:8px;background:#1a2530;border:2px solid #e91e63;padding:10px\">"
"<h2 style=\"color:#e91e63;font-size:0.95em;margin-bottom:8px\">&#x1F9B5; Wave Legs (Vẫy chân)</h2>"
"<div class=\"buttons\">"
"<button class=\"btn\" style=\"background:#e91e63;font-size:0.9em;padding:12px\" id=\"btnWaveRight\">&#x1F9B5; Vẫy chân phải<br><small style=\"font-size:0.7em;opacity:0.8\">(Nghiêng trái → Vẫy RL x3)</small></button>"
"<button class=\"btn\" style=\"background:#9c27b0;font-size:0.9em;padding:12px\" id=\"btnWaveLeft\">&#x1F9B5; Vẫy chân trái<br><small style=\"font-size:0.7em;opacity:0.8\">(Nghiêng phải → Vẫy LL x3)</small></button>"
"</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:8px;background:#1a2530;border:2px solid #c0392b;padding:10px\">"
"<h2 style=\"color:#c0392b;font-size:0.95em;margin-bottom:8px\">&#x1F480; Giả Chết (Play Dead)</h2>"
"<div class=\"buttons\">"
"<button class=\"btn\" style=\"background:#c0392b;font-size:1em;padding:14px;width:100%\" id=\"btnPlayDead\">&#x1F480; GIẢ CHẾT<br><small style=\"font-size:0.7em;opacity:0.8\">(😱 → Lảo đảo lùi → Nghiêng phải → RL↓35° → Giữ 2s)</small></button>"
"</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:8px;background:#1a2530;border:2px solid #e67e22;padding:10px\">"
"<h2 style=\"color:#e67e22;font-size:1em;margin-bottom:8px\">&#x1F3AC; Recording</h2>"
"<div style=\"display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-bottom:8px\">"
"<div style=\"background:#2c3e50;padding:8px;border-radius:8px;text-align:center\">"
"<div style=\"font-weight:bold;color:#3498db;font-size:0.9em;margin-bottom:4px\">Slot 1</div>"
"<div style=\"font-size:0.75em;color:#7f8c8d;margin-bottom:6px\" id=\"slot1Info\">-</div>"
"<button class=\"btn\" style=\"background:#e74c3c;font-size:1.2em;padding:10px 6px;width:100%;margin-bottom:4px;min-height:44px;border-radius:8px\" id=\"btnRec1\">&#x1F534; REC</button>"
"<button class=\"btn\" style=\"background:#7f8c8d;font-size:1.2em;padding:10px 6px;width:100%;margin-bottom:4px;min-height:44px;border-radius:8px\" id=\"btnStop1\">⏹ STOP</button>"
"<button class=\"btn\" style=\"background:#27ae60;font-size:1.2em;padding:10px 6px;width:100%;min-height:44px;border-radius:8px\" id=\"btnPlay1\">▶️ PLAY</button>"
"</div>"
"<div style=\"background:#2c3e50;padding:8px;border-radius:8px;text-align:center\">"
"<div style=\"font-weight:bold;color:#e74c3c;font-size:0.9em;margin-bottom:4px\">Slot 2</div>"
"<div style=\"font-size:0.75em;color:#7f8c8d;margin-bottom:6px\" id=\"slot2Info\">-</div>"
"<button class=\"btn\" style=\"background:#e74c3c;font-size:1.2em;padding:10px 6px;width:100%;margin-bottom:4px;min-height:44px;border-radius:8px\" id=\"btnRec2\">&#x1F534; REC</button>"
"<button class=\"btn\" style=\"background:#7f8c8d;font-size:1.2em;padding:10px 6px;width:100%;margin-bottom:4px;min-height:44px;border-radius:8px\" id=\"btnStop2\">⏹ STOP</button>"
"<button class=\"btn\" style=\"background:#27ae60;font-size:1.2em;padding:10px 6px;width:100%;min-height:44px;border-radius:8px\" id=\"btnPlay2\">▶️ PLAY</button>"
"</div>"
"<div style=\"background:#2c3e50;padding:8px;border-radius:8px;text-align:center\">"
"<div style=\"font-weight:bold;color:#9b59b6;font-size:0.9em;margin-bottom:4px\">Slot 3</div>"
"<div style=\"font-size:0.75em;color:#7f8c8d;margin-bottom:6px\" id=\"slot3Info\">-</div>"
"<button class=\"btn\" style=\"background:#e74c3c;font-size:1.2em;padding:10px 6px;width:100%;margin-bottom:4px;min-height:44px;border-radius:8px\" id=\"btnRec3\">&#x1F534; REC</button>"
"<button class=\"btn\" style=\"background:#7f8c8d;font-size:1.2em;padding:10px 6px;width:100%;margin-bottom:4px;min-height:44px;border-radius:8px\" id=\"btnStop3\">⏹ STOP</button>"
"<button class=\"btn\" style=\"background:#27ae60;font-size:1.2em;padding:10px 6px;width:100%;min-height:44px;border-radius:8px\" id=\"btnPlay3\">▶️ PLAY</button>"
"</div>"
"</div>"
"<div id=\"recStatus\" style=\"padding:8px;background:#34495e;border-radius:6px;font-size:0.85em;color:#27ae60;font-weight:bold\">⏸️ Ready</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:8px;background:#1a2530;border:2px solid #1abc9c;padding:10px\">"
"<h2 style=\"color:#1abc9c;font-size:0.95em;margin-bottom:8px\">&#x1F4E6; Export / Import Actions (JSON)</h2>"
"<div class=\"buttons\" style=\"margin-bottom:8px\">"
"<button class=\"btn\" style=\"background:#16a085;font-size:0.85em;padding:10px\" id=\"btnExport1\">&#x1F4E4; Export Slot 1</button>"
"<button class=\"btn\" style=\"background:#1abc9c;font-size:0.85em;padding:10px\" id=\"btnExport2\">&#x1F4E4; Export Slot 2</button>"
"<button class=\"btn\" style=\"background:#2ecc71;font-size:0.85em;padding:10px\" id=\"btnExport3\">&#x1F4E4; Export Slot 3</button>"
"<button class=\"btn\" style=\"background:#27ae60;font-size:0.85em;padding:10px\" id=\"btnImport\">&#x1F4E5; Import JSON</button>"
"</div>"
"<div style=\"background:#2c3e50;padding:8px;border-radius:6px\">"
"<label style=\"color:#1abc9c;font-size:0.7em;display:block;margin-bottom:4px\">&#x1F4DD; JSON Data:</label>"
"<textarea id=\"jsonArea\" rows=\"4\" style=\"width:100%;background:#1a252f;color:#ecf0f1;border:1px solid #1abc9c;border-radius:4px;padding:6px;font-family:monospace;font-size:0.7em;resize:vertical\" placeholder=\"Export sẽ hiện JSON ở đây. Hoặc paste JSON vào đây rồi nhấn Import...\"></textarea>"
"<div style=\"display:flex;gap:6px;margin-top:6px\">"
"<label style=\"color:#95a5a6;font-size:0.65em;white-space:nowrap;align-self:center\">Import vào Slot:</label>"
"<select id=\"importSlot\" style=\"background:#34495e;color:#ecf0f1;border:1px solid #1abc9c;border-radius:4px;padding:4px;font-size:0.75em\">"
"<option value=\"1\">Slot 1</option>"
"<option value=\"2\">Slot 2</option>"
"<option value=\"3\">Slot 3</option>"
"</select>"
"</div>"
"</div>"
"<div id=\"jsonStatus\" style=\"padding:6px;font-size:0.75em;color:#1abc9c;margin-top:6px\"></div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:6px;background:#1a2530;border:2px solid #f39c12;padding:8px\">"
"<h2 style=\"color:#f39c12;font-size:0.85em;margin-bottom:6px\">&#x1F50B; Battery Alert (Cảnh báo pin)</h2>"
"<div style=\"display:flex;align-items:center;justify-content:space-between;background:#2c3e50;padding:8px;border-radius:6px\">"
"<div style=\"flex:1\">"
"<div style=\"color:#ecf0f1;font-size:0.8em;font-weight:bold\">Popup & Sound</div>"
"<div style=\"color:#95a5a6;font-size:0.65em;margin-top:2px\">Bật/tắt thông báo pin yếu</div>"
"</div>"
"<label class=\"switch\" style=\"margin-left:10px\">"
"<input type=\"checkbox\" id=\"batteryAlertToggle\" checked>"
"<span class=\"slider\"></span>"
"</label>"
"</div>"
"</div>"
"<div class=\"calibration\" style=\"margin-top:6px;background:#1a2530;border:2px solid #9b59b6;padding:8px\">"
"<h2 style=\"color:#9b59b6;font-size:0.85em;margin-bottom:6px\">&#x1F308; LED Control (8 LED)</h2>"
"<div class=\"cal-item\">"
"<label>&#x1F3A8; Màu sắc</label>"
"<div class=\"cal-row\" style=\"gap:8px\">"
"<input type=\"color\" id=\"ledColor\" value=\"#ffffff\" style=\"width:50px;height:30px;border:none;cursor:pointer\">"
"<span class=\"cal-value\" id=\"ledColorDisp\">#FFFFFF</span>"
"</div>"
"</div>"
"<div class=\"cal-item\">"
"<label>&#x1F4A1; Độ sáng</label>"
"<div class=\"cal-row\"><input type=\"range\" id=\"ledBrightness\" min=\"0\" max=\"255\" value=\"128\"><span class=\"cal-value\" id=\"ledBrightnessDisp\">128</span></div>"
"</div>"
"<div class=\"cal-item\">"
"<label>⚡ Tốc độ hiệu ứng (ms)</label>"
"<div class=\"cal-row\"><input type=\"range\" id=\"ledSpeed\" min=\"10\" max=\"500\" value=\"50\"><span class=\"cal-value\" id=\"ledSpeedDisp\">50</span></div>"
"</div>"
"<div class=\"cal-item\">"
"<label>&#x1F3AF; Chế độ LED</label>"
"<div class=\"buttons\" style=\"flex-wrap:wrap;gap:4px\">"
"<button class=\"btn led-mode-btn\" data-mode=\"0\" style=\"background:#7f8c8d;font-size:0.65em;padding:4px 8px\">❌ Tắt</button>"
"<button class=\"btn led-mode-btn active\" data-mode=\"1\" style=\"background:#3498db;font-size:0.65em;padding:4px 8px\">&#x1F48E; Solid</button>"
"<button class=\"btn led-mode-btn\" data-mode=\"2\" style=\"background:#e74c3c;font-size:0.65em;padding:4px 8px\">&#x1F308; Rainbow</button>"
"<button class=\"btn led-mode-btn\" data-mode=\"3\" style=\"background:#27ae60;font-size:0.65em;padding:4px 8px\">&#x1F4A8; Breathing</button>"
"<button class=\"btn led-mode-btn\" data-mode=\"4\" style=\"background:#f39c12;font-size:0.65em;padding:4px 8px\">&#x1F3C3; Chase</button>"
"<button class=\"btn led-mode-btn\" data-mode=\"5\" style=\"background:#9b59b6;font-size:0.65em;padding:4px 8px\">⚡ Blink</button>"
"<button class=\"btn led-mode-btn\" data-mode=\"11\" style=\"background:linear-gradient(135deg,#e74c3c,#f39c12,#27ae60,#3498db);font-size:0.65em;padding:4px 8px\">&#x1F3B5; Music</button>"
"</div>"
"</div>"
"<div class=\"buttons\" style=\"margin-top:8px\">"
"<button class=\"btn-apply\" id=\"btnSaveLed\" style=\"background:#9b59b6\">&#x1F4BE; Lưu LED</button>"
"</div>"
"<div class=\"buttons\" style=\"margin-top:6px;gap:4px\">"
"<button class=\"btn\" style=\"background:#e74c3c;font-size:0.7em;padding:5px\" data-color=\"#ff0000\">&#x1F534;</button>"
"<button class=\"btn\" style=\"background:#27ae60;font-size:0.7em;padding:5px\" data-color=\"#00ff00\">&#x1F7E2;</button>"
"<button class=\"btn\" style=\"background:#3498db;font-size:0.7em;padding:5px\" data-color=\"#0000ff\">&#x1F535;</button>"
"<button class=\"btn\" style=\"background:#f1c40f;font-size:0.7em;padding:5px\" data-color=\"#ffff00\">&#x1F7E1;</button>"
"<button class=\"btn\" style=\"background:#9b59b6;font-size:0.7em;padding:5px\" data-color=\"#ff00ff\">&#x1F7E3;</button>"
"<button class=\"btn\" style=\"background:#1abc9c;font-size:0.7em;padding:5px\" data-color=\"#00ffff\">&#x1FA75;</button>"
"<button class=\"btn\" style=\"background:#ecf0f1;color:#2c3e50;font-size:0.7em;padding:5px\" data-color=\"#ffffff\">⚪</button>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab3\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:420px;margin:8px auto;background:#1a2530;border:2px solid #e91e63;padding:12px\">"
"<h2 style=\"color:#e91e63;font-size:1em;margin-bottom:10px\">&#x1F3B5; Stream Nhạc Online</h2>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<input type=\"text\" id=\"musicSearch\" placeholder=\"Tên bài hát...\" style=\"flex:1;padding:10px;border:2px solid #3498db;border-radius:8px;background:#2c3e50;color:#ecf0f1;font-size:0.9em\">"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<input type=\"text\" id=\"musicArtist\" placeholder=\"Ca sĩ (tuỳ chọn)...\" style=\"flex:1;padding:8px;border:2px solid #7f8c8d;border-radius:8px;background:#2c3e50;color:#ecf0f1;font-size:0.85em\">"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#e91e63;flex:1;font-size:0.9em;padding:12px\" id=\"btnMusicPlay\">&#x1F50D; Tìm &amp; Phát</button>"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.9em;padding:12px\" id=\"btnMusicStop\">⏹ Dừng</button>"
"</div>"
"<div id=\"musicInfo\" style=\"background:#2c3e50;border-radius:8px;padding:10px;margin-bottom:10px;min-height:60px\">"
"<div id=\"musicTitle\" style=\"color:#e91e63;font-size:0.95em;font-weight:bold;margin-bottom:4px\">Chưa phát nhạc</div>"
"<div id=\"musicArtistDisp\" style=\"color:#bdc3c7;font-size:0.8em;margin-bottom:4px\"></div>"
"<div id=\"musicStatus\" style=\"color:#3498db;font-size:0.75em\"></div>"
"<div id=\"musicTime\" style=\"color:#7f8c8d;font-size:0.7em;margin-top:4px\"></div>"
"</div>"
"<div id=\"lyricsBox\" style=\"background:#1a252f;border:1px solid #3498db;border-radius:8px;padding:10px;min-height:80px;max-height:200px;overflow-y:auto;text-align:center\">"
"<div id=\"lyricPrev\" style=\"color:#546e7a;font-size:0.75em;margin-bottom:6px\"></div>"
"<div id=\"lyricCurrent\" style=\"color:#e91e63;font-size:1em;font-weight:bold;margin-bottom:6px;text-shadow:0 0 10px rgba(233,30,99,0.3)\">♪ Lời bài hát ♪</div>"
"<div id=\"lyricNext\" style=\"color:#546e7a;font-size:0.75em\"></div>"
"</div>"
"<hr style=\"border:none;border-top:1px solid #34495e;margin:10px 0\">"
"<div style=\"display:flex;gap:6px;margin-bottom:8px\">"
"<input type=\"text\" id=\"streamUrlInput\" placeholder=\"&#x1F517; Dán link stream trực tiếp (http://...)\" style=\"flex:1;padding:10px;border:2px solid #e91e63;border-radius:8px;background:#2c3e50;color:#ecf0f1;font-size:0.9em\">"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#e91e63;flex:1;font-size:0.9em;padding:12px\" id=\"btnStreamUrlPlay\">&#x25B6; Phát URL</button>"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.9em;padding:12px\" id=\"btnStreamUrlStop\">⏹ Dừng</button>"
"</div>"
"<div style=\"margin-top:10px;background:#2c3e50;border-radius:8px;padding:10px\">"
"<label style=\"color:#27ae60;font-size:0.75em;display:block;margin-bottom:6px\">&#x1F310; Server 1:</label>"
"<div style=\"display:flex;gap:6px;margin-bottom:6px\">"
"<input type=\"text\" id=\"musicServerUrl\" placeholder=\"http://server1:port\" style=\"flex:1;padding:8px;border:2px solid #27ae60;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.8em\">"
"<button class=\"btn\" style=\"background:#27ae60;font-size:0.8em;padding:8px 14px\" id=\"btnSetServer\">&#x2705; Chọn</button>"
"</div>"
"<label style=\"color:#9b59b6;font-size:0.75em;display:block;margin-bottom:6px\">&#x1F310; Server 2:</label>"
"<div style=\"display:flex;gap:6px;margin-bottom:6px\">"
"<input type=\"text\" id=\"musicServerUrl2\" placeholder=\"http://server2:port\" style=\"flex:1;padding:8px;border:2px solid #9b59b6;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.8em\">"
"<button class=\"btn\" style=\"background:#9b59b6;font-size:0.8em;padding:8px 14px\" id=\"btnSetServer2\">&#x2705; Chọn</button>"
"</div>"
"<div id=\"serverStatus\" style=\"color:#7f8c8d;font-size:0.65em\"></div>"
"<hr style=\"border:none;border-top:1px solid #34495e;margin:8px 0\">"
"<label style=\"color:#3498db;font-size:0.75em;display:block;margin-bottom:6px\">&#x1F4FA; Video Server (MiniTV):</label>"
"<div style=\"display:flex;gap:6px;margin-bottom:4px\">"
"<input type=\"text\" id=\"tvServerUrl\" placeholder=\"http://192.168.x.x:8888\" style=\"flex:1;padding:8px;border:2px solid #3498db;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.8em\">"
"<button class=\"btn\" style=\"background:#3498db;font-size:0.8em;padding:8px 14px\" id=\"btnSetTvServer\">&#x2705; L&#432;u</button>"
"</div>"
"<div id=\"tvServerStatus\" style=\"color:#7f8c8d;font-size:0.65em\">Ch&#432;a thi&#7871;t l&#7853;p (m&#7863;c &#273;&#7883;nh: http://192.168.0.216:8888)</div>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab4\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:420px;margin:8px auto;background:#1a2530;border:2px solid #ff9800;padding:12px\">"
"<h2 style=\"color:#ff9800;font-size:1em;margin-bottom:10px\">&#x1F4C2; Nhạc Thẻ Nhớ SD</h2>"
"<div id=\"sdStatus\" style=\"color:#7f8c8d;font-size:0.8em;margin-bottom:8px\">Đang tải...</div>"
"<div id=\"sdBrowser\" style=\"background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:10px;max-height:300px;overflow-y:auto\">"
"<div id=\"sdPath\" style=\"color:#ff9800;font-size:0.75em;margin-bottom:6px;font-family:monospace\">/sdcard</div>"
"<div id=\"sdFileList\" style=\"font-size:0.85em\"></div>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:8px\">"
"<button class=\"btn\" style=\"background:#ff9800;flex:1;font-size:0.85em;padding:10px\" id=\"btnSdPlayAll\">▶️ Phát Tất Cả</button>"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.85em;padding:10px\" id=\"btnSdStop\">⏹ Dừng</button>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#7f8c8d;flex:1;font-size:0.8em;padding:8px\" id=\"btnSdPrev\">⏮ Trước</button>"
"<button class=\"btn\" style=\"background:#3498db;flex:1;font-size:0.8em;padding:8px\" id=\"btnSdPause\">⏸ Tạm Dừng</button>"
"<button class=\"btn\" style=\"background:#7f8c8d;flex:1;font-size:0.8em;padding:8px\" id=\"btnSdNext\">Tiếp ⏭</button>"
"</div>"
"<div style=\"display:flex;gap:8px;margin-bottom:10px;align-items:center\">"
"<span style=\"color:#7f8c8d;font-size:0.8em\">&#x1F501; Lặp lại:</span>"
"<select id=\"sdRepeatMode\" style=\"flex:1;padding:6px;border:2px solid #9b59b6;border-radius:6px;background:#2c3e50;color:#ecf0f1;font-size:0.8em\">"
"<option value=\"0\">Không lặp</option>"
"<option value=\"1\">Lặp 1 bài</option>"
"<option value=\"2\" selected>Lặp tất cả</option>"
"</select>"
"</div>"
"<div id=\"sdNowPlaying\" style=\"background:#2c3e50;border-radius:8px;padding:10px;min-height:40px\">"
"<div id=\"sdTrackName\" style=\"color:#ff9800;font-size:0.9em;font-weight:bold\">Chưa phát</div>"
"<div id=\"sdTrackInfo\" style=\"color:#7f8c8d;font-size:0.75em;margin-top:4px\"></div>"
"</div>"
"<hr style=\"border-color:#34495e;margin:12px 0\">"
"<h3 style=\"color:#2ecc71;font-size:0.9em;margin-bottom:8px\">Upload MP3</h3>"
"<div id=\"sdDropZone\" style=\"border:2px dashed #7f8c8d;border-radius:8px;padding:12px;margin-bottom:8px;text-align:center;cursor:pointer;background:#1a252f;transition:all 0.3s\">"
"<div style=\"color:#7f8c8d;font-size:0.8em;margin-bottom:6px\">&#x1F4C1; Kéo thả file hoặc chọn file</div>"
"<input type=\"file\" id=\"sdFileInput\" accept=\".mp3,.wav,.ogg,.flac,.avi\" multiple style=\"width:100%;font-size:0.75em;color:#ecf0f1;background:#2c3e50;border:1px solid #7f8c8d;border-radius:4px;padding:6px\">"
"</div>"
"<div id=\"sdFileListContainer\" style=\"display:none;background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:8px\">"
"<div style=\"display:flex;justify-content:space-between;align-items:center;margin-bottom:6px\">"
"<div id=\"sdFileCount\" style=\"color:#2ecc71;font-size:0.8em;font-weight:bold\">0 file</div>"
"<button onclick=\"sdClearFiles()\" style=\"background:#e74c3c;color:#fff;border:none;border-radius:4px;padding:4px 8px;font-size:0.7em;cursor:pointer\">Xóa tất cả</button>"
"</div>"
"<div id=\"sdFileItems\" style=\"max-height:150px;overflow-y:auto\"></div>"
"</div>"
"<button class=\"btn\" style=\"background:#2ecc71;width:100%;font-size:0.85em;padding:10px;margin-bottom:6px\" id=\"btnSdUpload\">Upload</button>"
"<div id=\"sdUploadProgress\" style=\"display:none;background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:8px\">"
"<div id=\"sdUploadText\" style=\"color:#2ecc71;font-size:0.8em;margin-bottom:4px\">Uploading...</div>"
"<div id=\"sdUploadTotal\" style=\"color:#7f8c8d;font-size:0.75em;margin-bottom:4px\">Tong: 0 / 0</div>"
"<div style=\"background:#34495e;border-radius:3px;height:8px;overflow:hidden;margin-bottom:4px\">"
"<div id=\"sdUploadBarFile\" style=\"background:#3498db;height:100%;width:0%;transition:width 0.2s\"></div>"
"</div>"
"<div style=\"background:#34495e;border-radius:3px;height:8px;overflow:hidden\">"
"<div id=\"sdUploadBar\" style=\"background:#2ecc71;height:100%;width:0%;transition:width 0.3s\"></div>"
"</div>"
"</div>"
"<hr style=\"border-color:#34495e;margin:8px 0\">"
"<button class=\"btn\" style=\"background:#c0392b;width:100%;font-size:0.8em;padding:8px\" id=\"btnSdDeleteFile\">Xoa file dang chon</button>"
"<div id=\"sdDeleteStatus\" style=\"color:#7f8c8d;font-size:0.75em;margin-top:4px\"></div>"
"<hr style=\"border-color:#34495e;margin:12px 0\">"
"<h3 style=\"color:#e74c3c;font-size:0.9em;margin-bottom:8px\">&#x1F3A4; Ghi Âm</h3>"
"<div style=\"display:flex;gap:6px;margin-bottom:8px;align-items:center\">"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.85em;padding:10px\" id=\"btnMicRecToggle\">&#x1F534; Bắt Đầu Ghi</button>"
"</div>"
"<div id=\"micRecStatus\" style=\"background:#2c3e50;border-radius:8px;padding:10px;text-align:center;margin-bottom:8px\">"
"<div id=\"micRecIndicator\" style=\"color:#7f8c8d;font-size:0.9em\">Sẵn sàng ghi âm</div>"
"<div id=\"micRecTimer\" style=\"color:#e74c3c;font-size:1.4em;font-weight:bold;font-family:monospace;margin-top:4px;display:none\">00:00</div>"
"</div>"
"<div id=\"micRecList\" style=\"background:#2c3e50;border-radius:8px;padding:8px;max-height:200px;overflow-y:auto\">"
"<div style=\"color:#7f8c8d;font-size:0.8em;text-align:center\">Chưa có bản ghi</div>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab5\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:600px;height:calc(100vh - 180px);display:flex;flex-direction:column;margin:8px auto;padding:0;overflow:hidden\">"
"<h2 style=\"color:#9b59b6;font-size:1em;padding:12px;margin:0;background:#1a252f;border-radius:8px 8px 0 0\">💬 Chat với AI</h2>"
"<div id=\"chatMessages\" style=\"flex:1;overflow-y:auto;padding:10px;background:#1a252f;display:flex;flex-direction:column;gap:8px\"></div>"
"<div style=\"padding:10px;background:#2c3e50;border-radius:0 0 8px 8px\">"
"<div style=\"display:flex;gap:8px\">"
"<input type=\"text\" id=\"chatInput\" placeholder=\"Nhập tin nhắn...\" style=\"flex:1;padding:10px;border:2px solid #9b59b6;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.9em\" onkeypress=\"if(event.key==='Enter')sendChatMessage()\">"
"<button class=\"btn\" style=\"background:#9b59b6;padding:10px 20px;font-size:0.9em\" onclick=\"sendChatMessage()\">📤 Gửi</button>"
"</div>"
"<div id=\"chatStatus\" style=\"color:#7f8c8d;font-size:0.75em;margin-top:6px;text-align:center\"></div>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab6\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:600px;margin:8px auto;padding:0\">"
"<h2 style=\"color:#e67e22;font-size:1em;padding:12px;margin:0;background:#1a252f;border-radius:8px 8px 0 0\">⏰ Báo thức & Hẹn giờ gửi tin</h2>"
"<div style=\"padding:12px;background:#2c3e50;border-radius:0 0 8px 8px\">"
"<div style=\"margin-bottom:16px\">"
"<h3 style=\"color:#e67e22;font-size:0.9em;margin-bottom:8px\">🔔 Thêm Báo thức</h3>"
"<div style=\"display:flex;gap:6px;align-items:center;margin-bottom:6px;flex-wrap:wrap\">"
"<input type=\"time\" id=\"alarmTime\" style=\"padding:8px;border:2px solid #e67e22;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.9em\">"
"<select id=\"alarmRepeat\" style=\"padding:8px;border:2px solid #e67e22;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.8em\">"
"<option value=\"once\">Một lần</option>"
"<option value=\"daily\">Hàng ngày</option>"
"<option value=\"weekday\">Thứ 2-6</option>"
"<option value=\"weekend\">T7-CN</option>"
"</select>"
"</div>"
"<div style=\"margin-bottom:6px\">"
"<label style=\"color:#7f8c8d;font-size:0.8em\">Nhạc báo thức (từ thẻ nhớ):</label>"
"<select id=\"alarmMusic\" style=\"width:100%;padding:8px;border:2px solid #e67e22;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.8em;margin-top:4px\">"
"<option value=\"\">⏳ Đang tải danh sách...</option>"
"</select>"
"</div>"
"<button class=\"btn\" style=\"background:#e67e22;width:100%;padding:10px;font-size:0.85em\" onclick=\"addAlarm()\">➕ Thêm báo thức</button>"
"</div>"
"<hr style=\"border-color:#34495e;margin:12px 0\">"
"<div style=\"margin-bottom:16px\">"
"<h3 style=\"color:#3498db;font-size:0.9em;margin-bottom:8px\">📨 Thêm Hẹn giờ gửi tin</h3>"
"<div style=\"display:flex;gap:6px;align-items:center;margin-bottom:6px;flex-wrap:wrap\">"
"<input type=\"time\" id=\"schedTime\" style=\"padding:8px;border:2px solid #3498db;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.9em\">"
"<select id=\"schedRepeat\" style=\"padding:8px;border:2px solid #3498db;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.8em\">"
"<option value=\"once\">Một lần</option>"
"<option value=\"daily\">Hàng ngày</option>"
"<option value=\"weekday\">Thứ 2-6</option>"
"<option value=\"weekend\">T7-CN</option>"
"</select>"
"</div>"
"<div style=\"margin-bottom:6px\">"
"<label style=\"color:#7f8c8d;font-size:0.8em\">Tin nhắn gửi cho AI:</label>"
"<input type=\"text\" id=\"schedMessage\" placeholder=\"VD: Nhắc tôi uống thuốc...\" style=\"width:100%;padding:8px;border:2px solid #3498db;border-radius:6px;background:#1a252f;color:#ecf0f1;font-size:0.85em;margin-top:4px;box-sizing:border-box\">"
"</div>"
"<button class=\"btn\" style=\"background:#3498db;width:100%;padding:10px;font-size:0.85em\" onclick=\"addSchedule()\">➕ Thêm hẹn giờ gửi tin</button>"
"</div>"
"<hr style=\"border-color:#34495e;margin:12px 0\">"
"<div>"
"<h3 style=\"color:#2ecc71;font-size:0.9em;margin-bottom:8px\">📋 Danh sách hẹn giờ</h3>"
"<div id=\"alarmList\" style=\"min-height:60px;color:#7f8c8d;font-size:0.85em\">Chưa có hẹn giờ nào</div>"
"</div>"
"<div id=\"alarmStatus\" style=\"color:#2ecc71;font-size:0.8em;margin-top:8px;text-align:center\"></div>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab7\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:420px;margin:8px auto;background:#1a2530;border:2px solid #e74c3c;padding:12px\">"
"<h2 style=\"color:#e74c3c;font-size:1em;margin-bottom:10px\">📻 Radio VOV Online</h2>"
"<div id=\"radioStation\" style=\"background:#2c3e50;border-radius:8px;padding:12px;margin-bottom:10px;text-align:center\">"
"<div id=\"radioStationName\" style=\"color:#e74c3c;font-size:1.1em;font-weight:bold;margin-bottom:6px\">Chưa phát radio</div>"
"<div id=\"radioState\" style=\"color:#3498db;font-size:0.8em;margin-bottom:8px\">⏹ Stopped</div>"
"<div style=\"display:flex;gap:6px;align-items:center;justify-content:center\">"
"<label style=\"color:#7f8c8d;font-size:0.8em\">🔊 Volume:</label>"
"<input type=\"range\" id=\"radioVolume\" min=\"0.5\" max=\"8\" step=\"0.5\" value=\"2\" style=\"flex:1;max-width:150px\">"
"<span id=\"radioVolVal\" style=\"color:#ecf0f1;font-size:0.9em;font-weight:bold;min-width:35px\">2.0x</span>"
"</div>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.9em;padding:12px\" id=\"btnRadioPlay\">▶️ Phát</button>"
"<button class=\"btn\" style=\"background:#95a5a6;flex:1;font-size:0.9em;padding:12px\" id=\"btnRadioStop\">⏹ Dừng</button>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#7f8c8d;flex:1;font-size:0.85em;padding:10px\" id=\"btnRadioPrev\">⏮ Trước</button>"
"<button class=\"btn\" style=\"background:#7f8c8d;flex:1;font-size:0.85em;padding:10px\" id=\"btnRadioNext\">Tiếp ⏭</button>"
"</div>"
"<div style=\"background:#2c3e50;border-radius:8px;padding:8px;max-height:300px;overflow-y:auto\">"
"<h3 style=\"color:#e74c3c;font-size:0.9em;margin-bottom:8px\">📻 Danh sách đài</h3>"
"<div id=\"radioStations\" style=\"font-size:0.85em\">Đang tải...</div>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab9\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:450px;margin:8px auto;background:#1a2530;border:2px solid #27ae60;padding:12px\">"
"<h2 style=\"color:#27ae60;font-size:1em;margin-bottom:10px\">&#x1F5BC; Album &#x1EA2;nh SD Card</h2>"
"<div id=\"albumStatus\" style=\"color:#7f8c8d;font-size:0.8em;margin-bottom:8px\">&#x1F4C2; /sdcard</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:8px;flex-wrap:wrap;align-items:center\">"
"<button class=\"btn\" id=\"btnAlbumBack\" style=\"background:#7f8c8d;font-size:0.8em;padding:6px 10px\">&#x25C0; L&#xEA;n</button>"
"<button class=\"btn\" id=\"btnAlbumRefresh\" style=\"background:#16a085;font-size:0.8em;padding:6px 10px\">&#x1F504;</button>"
"<select id=\"albumInterval\" style=\"background:#2c3e50;color:#ecf0f1;border:1px solid #16a085;border-radius:6px;padding:5px;font-size:0.8em\"><option value=\"2000\">2s</option><option value=\"3000\" selected>3s</option><option value=\"5000\">5s</option><option value=\"10000\">10s</option></select>"
"<button class=\"btn\" id=\"btnAlbumSlideshow\" style=\"background:#3498db;font-size:0.8em;padding:6px 10px\">&#x25B6; Chi&#x1EBF;u</button>"
"<button class=\"btn\" id=\"btnAlbumSlideshowStop\" style=\"background:#e74c3c;font-size:0.8em;padding:6px 10px;display:none\">&#x23F9;</button>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:8px;flex-wrap:wrap;align-items:center\">"
"<span style=\"color:#e67e22;font-size:0.75em;white-space:nowrap\">&#x1F4FA; ESP32:</span>"
"<button class=\"btn\" id=\"btnAlbumToDisplay\" style=\"background:#e67e22;font-size:0.8em;padding:5px 9px\" title=\"Chi&#x1EBF;u tr&#xEA;n m&#xE0;n h&#xEC;nh ESP32\">&#x25B6; B&#x1EAF;t</button>"
"<button class=\"btn\" id=\"btnAlbumDispPrev\" style=\"background:#2c3e50;font-size:0.8em;padding:5px 9px\">&#x23EE;</button>"
"<button class=\"btn\" id=\"btnAlbumDispNext\" style=\"background:#2c3e50;font-size:0.8em;padding:5px 9px\">&#x23ED;</button>"
"<button class=\"btn\" id=\"btnAlbumDispStop\" style=\"background:#7f8c8d;font-size:0.8em;padding:5px 9px\">&#x23F9; D&#x1EEB;ng</button>"
"<span id=\"albumDispStatus\" style=\"color:#bdc3c7;font-size:0.75em\"></span>"
"<div style=\"margin-bottom:10px\">"
"<input type=\"file\" id=\"albumFileInput\" accept=\"image/jpeg,image/png,image/bmp,image/gif\" multiple style=\"display:none\">"
"<button class=\"btn\" id=\"btnAlbumUpload\" style=\"background:#8e44ad;font-size:0.8em;padding:6px;width:100%\">&#x1F4E4; T&#x1EA3;i &#x1EA3;nh l&#xEA;n</button>"
"</div>"
"<div id=\"albumUploadProgress\" style=\"display:none;margin-bottom:8px\">"
"<div style=\"color:#bdc3c7;font-size:0.75em\">&#x23F3; <span id=\"albumUploadName\"></span></div>"
"<div style=\"background:#2c3e50;border-radius:4px;height:6px;margin-top:3px\"><div id=\"albumUploadBar\" style=\"background:#27ae60;height:100%;border-radius:4px;width:0%;transition:width 0.2s\"></div></div>"
"</div>"
"<div id=\"albumGrid\" style=\"display:grid;grid-template-columns:repeat(3,1fr);gap:6px\">"
"<div style=\"color:#7f8c8d;grid-column:1/-1;text-align:center;padding:20px\">&#x23F3; &#x110;ang t&#x1EA3;i...</div>"
"</div>"
"</div>"
"</div>"
"</div>"
"<div id=\"tab10\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:450px;margin:8px auto;background:#1a2530;border:2px solid #9b59b6;padding:12px\">"
"<h2 style=\"color:#9b59b6;font-size:1em;margin-bottom:10px\">&#x1F3AC; Qu&#x1EA3;n l&#xFD; Video AVI</h2>"
"<div id=\"aviStatus\" style=\"color:#7f8c8d;font-size:0.8em;margin-bottom:8px\">&#x23F3; &#x110;ang t&#x1EA3;i...</div>"
"<div style=\"background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:10px;max-height:300px;overflow-y:auto\">"
"<div id=\"aviFileList\" style=\"font-size:0.85em\"><div style=\"color:#7f8c8d;text-align:center;padding:20px\">&#x23F3; &#x110;ang t&#x1EA3;i...</div></div>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#9b59b6;flex:1;font-size:0.85em;padding:10px\" id=\"btnAviPlay\">&#x25B6; Ph&#xE1;t video</button>"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.85em;padding:10px\" id=\"btnAviDelete\">&#x1F5D1; X&#xF3;a file</button>"
"</div>"
"<hr style=\"border-color:#34495e;margin:10px 0\">"
"<h3 style=\"color:#9b59b6;font-size:0.9em;margin-bottom:8px\">&#x1F4E4; T&#x1EA3;i AVI l&#xEA;n SD card</h3>"
"<div style=\"border:2px dashed #7f8c8d;border-radius:8px;padding:10px;margin-bottom:8px;background:#1a252f\">"
"<input type=\"file\" id=\"aviFileInput\" accept=\".avi,video/avi,video/x-msvideo\" multiple style=\"width:100%;font-size:0.75em;color:#ecf0f1;background:#2c3e50;border:1px solid #7f8c8d;border-radius:4px;padding:6px\">"
"</div>"
"<button class=\"btn\" style=\"background:#9b59b6;width:100%;font-size:0.85em;padding:10px;margin-bottom:6px\" id=\"btnAviUpload\">&#x2B06; Upload AVI</button>"
"<div id=\"aviUploadProgress\" style=\"display:none;background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:8px\">"
"<div id=\"aviUploadText\" style=\"color:#9b59b6;font-size:0.8em;margin-bottom:4px\">Uploading...</div>"
"<div style=\"background:#34495e;border-radius:3px;height:8px;overflow:hidden\">"
"<div id=\"aviUploadBar\" style=\"background:#9b59b6;height:100%;width:0%;transition:width 0.3s\"></div>"
"</div>"
"</div>"
"<div id=\"aviDeleteStatus\" style=\"color:#7f8c8d;font-size:0.75em;margin-top:4px\"></div>"
"</div>"
"</div>"
"<div id=\"tab11\" class=\"tab-content\">"
"<div class=\"calibration\" style=\"max-width:450px;margin:8px auto;background:#1a2530;border:2px solid #1abc9c;padding:12px\">"
"<h2 style=\"color:#1abc9c;font-size:1em;margin-bottom:10px\">&#x1F50A; Qu&#x1EA3;n l&#xFD; &#xC2;m thanh</h2>"
"<div id=\"audioStatus\" style=\"color:#7f8c8d;font-size:0.8em;margin-bottom:8px\">&#x23F3; &#x110;ang t&#x1EA3;i...</div>"
"<div style=\"background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:10px;max-height:300px;overflow-y:auto\">"
"<div id=\"audioFileList\" style=\"font-size:0.85em\"><div style=\"color:#7f8c8d;text-align:center;padding:20px\">&#x23F3; &#x110;ang t&#x1EA3;i...</div></div>"
"</div>"
"<div style=\"display:flex;gap:6px;margin-bottom:10px\">"
"<button class=\"btn\" style=\"background:#1abc9c;flex:1;font-size:0.85em;padding:10px\" id=\"btnAudioPlay\">&#x25B6; Ph&#xE1;t</button>"
"<button class=\"btn\" style=\"background:#e74c3c;flex:1;font-size:0.85em;padding:10px\" id=\"btnAudioDelete\">&#x1F5D1; X&#xF3;a file</button>"
"</div>"
"<hr style=\"border-color:#34495e;margin:10px 0\">"
"<h3 style=\"color:#1abc9c;font-size:0.9em;margin-bottom:8px\">&#x1F4E4; T&#x1EA3;i &#xE2;m thanh l&#xEA;n SD card</h3>"
"<div style=\"display:flex;gap:8px;margin-bottom:8px\">"
"<select id=\"audioUploadType\" style=\"background:#2c3e50;color:#ecf0f1;border:1px solid #1abc9c;border-radius:6px;padding:6px;font-size:0.8em\">"
"<option value=\"mp3\">&#x1F3B5; MP3</option>"
"<option value=\"ogg\">&#x1F509; OGG</option>"
"<option value=\"wav\">&#x1F3B6; WAV</option>"
"<option value=\"avi\">&#x1F3AC; AVI</option>"
"</select>"
"<div style=\"flex:1;border:2px dashed #7f8c8d;border-radius:8px;padding:6px;background:#1a252f\">"
"<input type=\"file\" id=\"audioFileInput\" accept=\".mp3,.ogg,.wav,.avi\" multiple style=\"width:100%;font-size:0.75em;color:#ecf0f1\">"
"</div>"
"</div>"
"<button class=\"btn\" style=\"background:#1abc9c;width:100%;font-size:0.85em;padding:10px;margin-bottom:6px\" id=\"btnAudioUpload\">&#x2B06; Upload &#xC2;m thanh</button>"
"<div id=\"audioUploadProgress\" style=\"display:none;background:#2c3e50;border-radius:8px;padding:8px;margin-bottom:8px\">"
"<div id=\"audioUploadText\" style=\"color:#1abc9c;font-size:0.8em;margin-bottom:4px\">Uploading...</div>"
"<div style=\"background:#34495e;border-radius:3px;height:8px;overflow:hidden\">"
"<div id=\"audioUploadBar\" style=\"background:#1abc9c;height:100%;width:0%;transition:width 0.3s\"></div>"
"</div>"
"</div>"
"<div id=\"audioDeleteStatus\" style=\"color:#7f8c8d;font-size:0.75em;margin-top:4px\"></div>"
"</div>"
"</div>"
"<div id=\"tab2\" class=\"tab-content\">"
"<div class=\"calibration\">"
"<div class=\"cal-section\">"
"<h3>💤 Hẹn giờ ngủ (Sleep Timer)</h3>"
"<div class=\"cal-item\">"
"<label title=\"Thời gian không hoạt động trước khi màn hình tối (Sleep idle dimming)\">😴 Sleep (tắt màn hình)</label>"
"<select id=\"sleepSec\" style=\"flex:1;padding:6px;border:2px solid #3498db;border-radius:6px;background:#2c3e50;color:#ecf0f1;font-size:0.85em\">"
"<option value=\"-1\">Không bao giờ</option>"
"<option value=\"30\">30 giây</option>"
"<option value=\"60\">1 phút</option>"
"<option value=\"120\">2 phút</option>"
"<option value=\"180\">3 phút</option>"
"<option value=\"300\">5 phút</option>"
"<option value=\"600\">10 phút</option>"
"</select>"
"</div>"
"<div class=\"cal-item\">"
"<label title=\"Thời gian không hoạt động trước khi vào chế độ ngủ sâu tiết kiệm pin (Deep sleep shutdown)\">🔋 Deep Sleep (tắt nguồn)</label>"
"<select id=\"shutdownSec\" style=\"flex:1;padding:6px;border:2px solid #e74c3c;border-radius:6px;background:#2c3e50;color:#ecf0f1;font-size:0.85em\">"
"<option value=\"-1\">Không bao giờ</option>"
"<option value=\"60\">1 phút</option>"
"<option value=\"120\">2 phút</option>"
"<option value=\"180\">3 phút</option>"
"<option value=\"300\">5 phút</option>"
"<option value=\"600\">10 phút</option>"
"<option value=\"900\">15 phút</option>"
"<option value=\"1800\">30 phút</option>"
"<option value=\"3600\">1 giờ</option>"
"</select>"
"</div>"
"<button class=\"btn-apply\" id=\"btnSaveSleep\" style=\"background:#9b59b6;margin-top:6px\">💾 Lưu Sleep Timer</button>"
"<div id=\"sleepStatus\" style=\"color:#7f8c8d;font-size:0.75em;margin-top:4px;text-align:center\"></div>"
"</div>"
"<div class=\"cal-section\">"
"<h3>⚡ Tiết kiệm pin khi nghe nhạc</h3>"
"<div style=\"display:flex;align-items:center;gap:10px;padding:8px;background:#2c3e50;border-radius:8px\">"
"<label style=\"color:#ecf0f1;font-size:0.85em;flex:1\">🔋 Tắt LED &amp; Giảm sáng màn hình</label>"
"<label class=\"switch\"><input type=\"checkbox\" id=\"musicPowerSave\"><span class=\"slider round\"></span></label>"
"</div>"
"<div style=\"color:#7f8c8d;font-size:0.7em;margin-top:4px\">Bật để tắt LED và giảm sáng màn hình khi đang phát nhạc, tiết kiệm pin đáng kể.</div>"
"</div>"
"<div class=\"cal-section\">"
"<h3>📦 Xuất / Nhập cấu hình (JSON)</h3>"
"<div style=\"display:flex;gap:6px;margin-bottom:6px\">"
"<button class=\"btn\" style=\"background:#16a085;flex:1;font-size:0.8em;padding:8px\" id=\"btnCfgExport\">📤 Xuất cấu hình</button>"
"<button class=\"btn\" style=\"background:#27ae60;flex:1;font-size:0.8em;padding:8px\" id=\"btnCfgImport\">📥 Nhập cấu hình</button>"
"</div>"
"<textarea id=\"cfgJsonArea\" rows=\"4\" style=\"width:100%;background:#1a252f;color:#ecf0f1;border:1px solid #1abc9c;border-radius:4px;padding:6px;font-family:monospace;font-size:0.7em;resize:vertical\" placeholder=\"Nhấn Xuất để xem JSON. Hoặc paste JSON vào đây rồi nhấn Nhập...\"></textarea>"
"<div id=\"cfgStatus\" style=\"color:#7f8c8d;font-size:0.7em;margin-top:4px;text-align:center\"></div>"
"</div>"
"</div>"
"</div>"
"<div id=\"albumLightbox\" style=\"display:none;position:fixed;top:0;left:0;width:100%;height:100%;background:rgba(0,0,0,0.93);z-index:9999;flex-direction:column;align-items:center;justify-content:center\">"
"<div style=\"display:flex;gap:8px;margin-bottom:10px;padding:0 10px\">"
"<button id=\"btnLbPrev\" style=\"background:#34495e;color:#fff;border:none;border-radius:6px;padding:8px 16px;font-size:1.1em;cursor:pointer\">&#x25C0;</button>"
"<button id=\"btnLbNext\" style=\"background:#34495e;color:#fff;border:none;border-radius:6px;padding:8px 16px;font-size:1.1em;cursor:pointer\">&#x25B6;</button>"
"<button id=\"btnLbClose\" style=\"background:#e74c3c;color:#fff;border:none;border-radius:6px;padding:8px 16px;font-size:1.1em;cursor:pointer\">&#x2715;</button>"
"</div>"
"<img id=\"albumLightboxImg\" style=\"max-width:95vw;max-height:80vh;border-radius:8px;object-fit:contain\" src=\"\" alt=\"\">"
"<div id=\"albumLightboxCaption\" style=\"color:#ecf0f1;font-size:0.8em;margin-top:8px;text-align:center;max-width:90vw;overflow:hidden;text-overflow:ellipsis;white-space:nowrap\"></div>"
"</div>"
"<script>"
"/* switchTab defined below after SD Card section */"
"document.getElementById('batteryAlertToggle').onchange=()=>{"
"const isEnabled=document.getElementById('batteryAlertToggle').checked;"
"localStorage.setItem('batteryAlert',isEnabled?'1':'0');"
"};"
"function fb(id){const b=document.getElementById(id);b.classList.add('clicked');setTimeout(()=>b.classList.remove('clicked'),150);}"
"/* LED Control */"
"let ledMode=1;"
"function updateLedColor(){"
"const c=document.getElementById('ledColor').value;"
"document.getElementById('ledColorDisp').textContent=c.toUpperCase();"
"const r=parseInt(c.substr(1,2),16);"
"const g=parseInt(c.substr(3,2),16);"
"const b=parseInt(c.substr(5,2),16);"
"const br=document.getElementById('ledBrightness').value;"
"const spd=document.getElementById('ledSpeed').value;"
"fetch('/led?r='+r+'&g='+g+'&b='+b+'&br='+br+'&mode='+ledMode+'&speed='+spd);"
"}"
"function setLedMode(m){"
"ledMode=m;"
"document.querySelectorAll('.led-mode-btn').forEach(b=>b.classList.remove('active'));"
"document.querySelector('.led-mode-btn[data-mode=\"'+m+'\"]').classList.add('active');"
"updateLedColor();"
"}"
"document.getElementById('ledColor').oninput=updateLedColor;"
"document.getElementById('ledBrightness').oninput=()=>{"
"document.getElementById('ledBrightnessDisp').textContent=document.getElementById('ledBrightness').value;"
"updateLedColor();"
"};"
"document.getElementById('ledSpeed').oninput=()=>{"
"document.getElementById('ledSpeedDisp').textContent=document.getElementById('ledSpeed').value;"
"updateLedColor();"
"};"
"document.querySelectorAll('.led-mode-btn').forEach(b=>{"
"b.onclick=()=>setLedMode(parseInt(b.dataset.mode));"
"});"
"document.querySelectorAll('[data-color]').forEach(b=>{"
"b.onclick=()=>{"
"document.getElementById('ledColor').value=b.dataset.color;"
"updateLedColor();"
"};"
"});"
"document.getElementById('btnSaveLed').onclick=()=>{"
"fetch('/led?save=1');"
"document.getElementById('btnSaveLed').textContent='✅ Đã lưu!';"
"setTimeout(()=>document.getElementById('btnSaveLed').textContent='💾 Lưu LED',1500);"
"};"
"/* Load LED state */"
"fetch('/get_led').then(r=>r.json()).then(d=>{"
"if(d.r!==undefined&&d.g!==undefined&&d.b!==undefined){"
"const hex='#'+d.r.toString(16).padStart(2,'0')+d.g.toString(16).padStart(2,'0')+d.b.toString(16).padStart(2,'0');"
"document.getElementById('ledColor').value=hex;"
"document.getElementById('ledColorDisp').textContent=hex.toUpperCase();"
"}"
"if(d.br!==undefined){document.getElementById('ledBrightness').value=d.br;document.getElementById('ledBrightnessDisp').textContent=d.br;}"
"if(d.speed!==undefined){document.getElementById('ledSpeed').value=d.speed;document.getElementById('ledSpeedDisp').textContent=d.speed;}"
"if(d.mode!==undefined){"
"ledMode=d.mode;"
"document.querySelectorAll('.led-mode-btn').forEach(b=>b.classList.remove('active'));"
"const activeBtn=document.querySelector('.led-mode-btn[data-mode=\"'+d.mode+'\"]');"
"if(activeBtn)activeBtn.classList.add('active');"
"}"
"});"
"/* Music Player */"
"let musicPollTimer=null;"
"document.getElementById('btnMusicPlay').onclick=()=>{"
"const song=document.getElementById('musicSearch').value.trim();"
"if(!song){document.getElementById('musicTitle').textContent='Vui long nhap ten bai hat!';return;}"
"const artist=document.getElementById('musicArtist').value.trim();"
"document.getElementById('musicTitle').textContent='Dang tim: '+song+'...';"
"document.getElementById('musicStatus').textContent='';"
"document.getElementById('lyricCurrent').textContent='Dang tai...';"
"document.getElementById('btnMusicPlay').classList.add('running');"
"fetch('/music_search?song='+encodeURIComponent(song)+'&artist='+encodeURIComponent(artist))"
".then(r=>r.json()).then(d=>{"
"document.getElementById('btnMusicPlay').classList.remove('running');"
"if(d.status==='ok'){startMusicPoll();}else{document.getElementById('musicTitle').textContent=d.msg||'Loi tim bai hat!';}"
"}).catch(()=>{document.getElementById('btnMusicPlay').classList.remove('running');document.getElementById('musicTitle').textContent='Loi ket noi!';});"
"};"
"document.getElementById('btnMusicStop').onclick=()=>{fetch('/music_stop');stopMusicPoll();document.getElementById('musicTitle').textContent='Da dung';document.getElementById('musicStatus').textContent='';document.getElementById('lyricCurrent').textContent='';document.getElementById('lyricPrev').textContent='';document.getElementById('lyricNext').textContent='';document.getElementById('musicTime').textContent='';};"
"function maskUrl(u){return u&&u.length>12?'************'+u.substring(12):u;}"
"document.getElementById('btnSetServer').onclick=()=>{"
"const url=document.getElementById('musicServerUrl').value.trim();"
"if(!url){document.getElementById('serverStatus').textContent='Vui lòng nhập URL!';return;}"
"if(url.startsWith('****')){document.getElementById('serverStatus').textContent='⚠️ Nhập URL đầy đủ để thay đổi!';return;}"
"const btn=document.getElementById('btnSetServer');"
"const st=document.getElementById('serverStatus');"
"btn.textContent='...';st.textContent='Đang lưu...';"
"fetch('/music_server?url='+encodeURIComponent(url)).then(r=>r.json()).then(d=>{"
"if(d.status==='ok'){btn.textContent='✅ Chọn';st.textContent='✅ Đang dùng Server 1: '+maskUrl(url);document.getElementById('musicServerUrl').value=maskUrl(url);"
"document.getElementById('btnSetServer').style.background='#27ae60';"
"document.getElementById('btnSetServer2').style.background='#7f8c8d';"
"}else{btn.textContent='❌ Chọn';st.textContent='❌ Lỗi!';}"
"setTimeout(()=>{btn.textContent='✅ Chọn';},2000);"
"}).catch(()=>{btn.textContent='❌ Chọn';st.textContent='❌ Lỗi kết nối!';setTimeout(()=>{btn.textContent='✅ Chọn';},2000);});"
"};"
"document.getElementById('btnSetServer2').onclick=()=>{"
"const url=document.getElementById('musicServerUrl2').value.trim();"
"if(!url){document.getElementById('serverStatus').textContent='Vui lòng nhập URL!';return;}"
"if(url.startsWith('****')){document.getElementById('serverStatus').textContent='⚠️ Nhập URL đầy đủ để thay đổi!';return;}"
"const btn=document.getElementById('btnSetServer2');"
"const st=document.getElementById('serverStatus');"
"btn.textContent='...';st.textContent='Đang lưu...';"
"fetch('/music_server?url='+encodeURIComponent(url)).then(r=>r.json()).then(d=>{"
"if(d.status==='ok'){btn.textContent='✅ Chọn';st.textContent='✅ Đang dùng Server 2: '+maskUrl(url);document.getElementById('musicServerUrl2').value=maskUrl(url);"
"document.getElementById('btnSetServer2').style.background='#9b59b6';"
"document.getElementById('btnSetServer').style.background='#7f8c8d';"
"fetch('/music_server2?url='+encodeURIComponent(url));"
"}else{btn.textContent='❌ Chọn';st.textContent='❌ Lỗi!';}"
"setTimeout(()=>{btn.textContent='✅ Chọn';},2000);"
"}).catch(()=>{btn.textContent='❌ Chọn';st.textContent='❌ Lỗi kết nối!';setTimeout(()=>{btn.textContent='✅ Chọn';},2000);});"
"};"
"document.getElementById('musicSearch').addEventListener('keydown',(e)=>{if(e.key==='Enter'){document.getElementById('btnMusicPlay').click();}});"
"document.getElementById('btnStreamUrlPlay').onclick=()=>{"
"const url=document.getElementById('streamUrlInput').value.trim();"
"if(!url){document.getElementById('musicTitle').textContent='Vui lòng nhập URL stream!';return;}"
"document.getElementById('musicTitle').textContent='Đang kết nối...';"
"document.getElementById('musicStatus').textContent='';"
"document.getElementById('btnStreamUrlPlay').classList.add('running');"
"fetch('/music_stream_url?url='+encodeURIComponent(url)).then(r=>r.json()).then(d=>{"
"document.getElementById('btnStreamUrlPlay').classList.remove('running');"
"if(d.status==='ok'){startMusicPoll();}else{document.getElementById('musicTitle').textContent=d.msg||'Lỗi phát URL!';}"
"}).catch(()=>{document.getElementById('btnStreamUrlPlay').classList.remove('running');document.getElementById('musicTitle').textContent='Lỗi kết nối!';});"
"};"
"document.getElementById('btnStreamUrlStop').onclick=()=>{fetch('/music_stop');stopMusicPoll();document.getElementById('musicTitle').textContent='Đã dừng';document.getElementById('musicStatus').textContent='';document.getElementById('lyricCurrent').textContent='';document.getElementById('lyricPrev').textContent='';document.getElementById('lyricNext').textContent='';document.getElementById('musicTime').textContent='';};"
"document.getElementById('streamUrlInput').addEventListener('keydown',(e)=>{if(e.key==='Enter'){document.getElementById('btnStreamUrlPlay').click();}});"
"document.getElementById('btnSetTvServer').onclick=()=>{"
"const url=document.getElementById('tvServerUrl').value.trim();"
"if(!url){document.getElementById('tvServerStatus').textContent='Vui l\u00f2ng nh\u1eadp URL!';return;}"
"const btn=document.getElementById('btnSetTvServer');"
"const st=document.getElementById('tvServerStatus');"
"btn.textContent='...';st.textContent='\u0110ang l\u01b0u...';"
"fetch('/minitv_server?url='+encodeURIComponent(url)).then(r=>r.json()).then(d=>{"
"if(d.status==='ok'){btn.textContent='\u2705 L\u01b0u';st.textContent='\u2705 \u0110\u00e3 l\u01b0u: '+url;}else{btn.textContent='\u274c L\u01b0u';st.textContent='\u274c L\u1ed7i!';}"
"setTimeout(()=>{btn.textContent='\u2705 L\u01b0u';},2000);"
"}).catch(()=>{btn.textContent='\u274c L\u01b0u';st.textContent='\u274c L\u1ed7i k\u1ebft n\u1ed1i!';setTimeout(()=>{btn.textContent='\u2705 L\u01b0u';},2000);});"
"};" 
"function startMusicPoll(){stopMusicPoll();musicPollTimer=setInterval(pollMusicStatus,800);}"
"function stopMusicPoll(){if(musicPollTimer){clearInterval(musicPollTimer);musicPollTimer=null;}}"
"function pollMusicStatus(){"
"fetch('/music_status').then(r=>r.json()).then(d=>{"
"document.getElementById('musicTitle').textContent=d.title||'---';"
"document.getElementById('musicArtistDisp').textContent=d.artist||'';"
"document.getElementById('musicStatus').textContent=d.status||'';"
"const mins=Math.floor(d.time_ms/60000);const secs=Math.floor((d.time_ms%60000)/1000);"
"document.getElementById('musicTime').textContent=mins+':'+String(secs).padStart(2,'0');"
"if(d.lyric){document.getElementById('lyricCurrent').textContent=d.lyric;}"
"if(d.lyric_prev){document.getElementById('lyricPrev').textContent=d.lyric_prev;}else{document.getElementById('lyricPrev').textContent='';}"
"if(d.lyric_next){document.getElementById('lyricNext').textContent=d.lyric_next;}else{document.getElementById('lyricNext').textContent='';}"
"if(d.state===0){stopMusicPoll();document.getElementById('musicStatus').textContent='Ket thuc';}"
"}).catch(()=>{});}"
"/* SD Card Player */"
"let sdCurrentPath='/sdcard';"
"let sdPollTimer=null;"
"function sdLoadDir(path){"
"sdCurrentPath=path;"
"document.getElementById('sdPath').textContent=path;"
"document.getElementById('sdFileList').innerHTML='<div style=\"color:#7f8c8d\">Đang tải...</div>';"
"fetch('/sd_list?path='+encodeURIComponent(path)).then(r=>r.json()).then(d=>{"
"if(!d.mounted){document.getElementById('sdStatus').textContent='❌ Thẻ nhớ không có';document.getElementById('sdFileList').innerHTML='';return;}"
"document.getElementById('sdStatus').textContent='✅ SD: '+d.total+' file MP3';"
"let html='';"
"if(path!=='/sdcard'){html+='<div style=\"padding:6px;cursor:pointer;color:#ff9800;border-bottom:1px solid #34495e\" onclick=\"sdLoadDir(\\''+path.substring(0,path.lastIndexOf('/'))+'\\')\">&#128193; .. (Quay lại)</div>';}"
"d.files.forEach(f=>{"
"if(f.dir){html+='<div style=\"padding:6px;cursor:pointer;color:#3498db;border-bottom:1px solid #34495e\" onclick=\"sdLoadDir(\\''+f.path+'\\')\">&#128193; '+f.name+'</div>';}"
"else{const sz=f.size>1048576?(f.size/1048576).toFixed(1)+'MB':(f.size/1024).toFixed(0)+'KB';"
"html+='<div style=\"padding:6px;cursor:pointer;color:#ecf0f1;border-bottom:1px solid #34495e;display:flex;justify-content:space-between;align-items:center\" onclick=\"sdPlayFile(\\''+f.path.replace(/'/g,\"\\\\'\")+'\\')\"><span>&#9835; '+f.name+'</span><span style=\"color:#7f8c8d;font-size:0.7em\">'+sz+'</span></div>';}"
"});"
"if(d.files.length===0)html='<div style=\"color:#7f8c8d;padding:10px;text-align:center\">Thư mục trống</div>';"
"document.getElementById('sdFileList').innerHTML=html;"
"}).catch(()=>{document.getElementById('sdFileList').innerHTML='<div style=\"color:#e74c3c\">Lỗi kết nối</div>';});}"
"function sdPlayFile(path){sdSelectedFile=path;fetch('/sd_play?path='+encodeURIComponent(path)).then(r=>r.json()).then(d=>{if(d.status==='ok'){startSdPoll();}});}"
"document.getElementById('btnSdPlayAll').onclick=()=>{fetch('/sd_play_all?path='+encodeURIComponent(sdCurrentPath)).then(r=>r.json()).then(d=>{document.getElementById('sdTrackName').textContent='Đang phát...';startSdPoll();});};"
"document.getElementById('btnSdStop').onclick=()=>{fetch('/sd_stop');stopSdPoll();document.getElementById('sdTrackName').textContent='Đã dừng';document.getElementById('sdTrackInfo').textContent='';};"
"document.getElementById('btnSdPrev').onclick=()=>{fetch('/sd_prev');startSdPoll();};"
"document.getElementById('btnSdNext').onclick=()=>{fetch('/sd_next');startSdPoll();};"
"document.getElementById('btnSdPause').onclick=()=>{fetch('/sd_pause').then(r=>r.json()).then(d=>{document.getElementById('btnSdPause').textContent=d.paused?'▶ Tiếp tục':'⏸ Tạm Dừng';});};"
"(function(){var sel=document.getElementById('sdRepeatMode');if(!sel){console.error('sdRepeatMode not found');return;}"
"sel.addEventListener('change',function(){var m=sel.value;console.log('Repeat mode->'+m);"
"fetch('/sd_repeat?mode='+m).then(function(r){return r.json();}).then(function(d){console.log('Server confirmed mode:'+d.mode);sel.style.borderColor=d.mode==m?'#2ecc71':'#e74c3c';"
"setTimeout(function(){sel.style.borderColor='#9b59b6';},1500);}).catch(function(e){console.error('Repeat fetch error:',e);sel.style.borderColor='#e74c3c';});});"
"})();"
"function loadSdRepeatMode(){fetch('/sd_repeat').then(r=>r.json()).then(d=>{document.getElementById('sdRepeatMode').value=d.mode;}).catch(()=>{});}"
"function startSdPoll(){stopSdPoll();sdPollTimer=setInterval(pollSdStatus,1000);}"
"function stopSdPoll(){if(sdPollTimer){clearInterval(sdPollTimer);sdPollTimer=null;}}"
"function pollSdStatus(){"
"fetch('/sd_status').then(r=>r.json()).then(d=>{"
"if(d.track){const nm=d.track.split('/').pop();document.getElementById('sdTrackName').textContent=nm;}"
"document.getElementById('sdTrackInfo').textContent='Bài '+(d.index+1)+'/'+d.total+' | '+(d.state===1?'▶ Đang phát':d.state===2?'⏸ Tạm dừng':'⏹ Dừng');"
"document.getElementById('btnSdPause').textContent=d.state===2?'▶ Tiếp tục':'⏸ Tạm Dừng';"
"if(typeof d.repeat_mode!=='undefined'){document.getElementById('sdRepeatMode').value=d.repeat_mode;}"
"if(d.state===0){stopSdPoll();}"
"}).catch(()=>{});}"
"/* Auto-load SD on tab switch */"
"const origSwitch=switchTab;"
"function switchTab(n){"
"document.querySelectorAll('.tab-content').forEach(t=>t.classList.remove('active'));"
"document.querySelectorAll('.tab').forEach(t=>t.classList.remove('active'));"
"document.getElementById('tab'+n).classList.add('active');"
"var tb=document.querySelector('.tab[data-tab=\"'+n+'\"]');if(tb)tb.classList.add('active');"
"stopSdPoll();stopRadioPoll();"
"if(n===3){"
"fetch('/minitv_server').then(r=>r.json()).then(d=>{if(d.url){document.getElementById('tvServerUrl').value=d.url;document.getElementById('tvServerStatus').textContent='\u2705 Hi\u1ec7n t\u1ea1i: '+d.url;}}).catch(()=>{});"
"fetch('/music_server').then(r=>r.json()).then(d=>{if(d.url){const cur=d.url;"
"document.getElementById('musicServerUrl').value=maskUrl(cur);"
"fetch('/music_server2').then(r=>r.json()).then(d2=>{"
"if(d2.url){document.getElementById('musicServerUrl2').value=maskUrl(d2.url);}"
"if(d2.url&&cur===d2.url){document.getElementById('serverStatus').textContent='✅ Đang dùng Server 2: '+maskUrl(cur);"
"document.getElementById('btnSetServer2').style.background='#9b59b6';document.getElementById('btnSetServer').style.background='#7f8c8d';}"
"else{document.getElementById('serverStatus').textContent='✅ Đang dùng Server 1: '+maskUrl(cur);"
"document.getElementById('btnSetServer').style.background='#27ae60';document.getElementById('btnSetServer2').style.background='#7f8c8d';}"
"}).catch(()=>{document.getElementById('serverStatus').textContent='Server: '+maskUrl(cur);});"
"}}).catch(()=>{});"
"}"
"if(n===4){sdLoadDir(sdCurrentPath);loadSdRepeatMode();startSdPoll();micRecLoadList();}"
"if(n===5){loadChatHistory();}"
"if(n===6){loadAlarms();loadAlarmMusicList();}"
"if(n===7){loadRadioStatus();startRadioPoll();}"
"if(n===9){loadAlbumDir(albumCurrentPath);}"
"if(n===10){loadAviFiles();}"
"if(n===11){loadAudioFiles();}"
"}"
"/* SD Upload */"
"let sdSelectedFile=null;"
"let sdUploadQueue=[];"
"function fmtSz(b){return b>1048576?(b/1048576).toFixed(1)+' MB':b>1024?(b/1024).toFixed(0)+' KB':b+' B';}"
"function sdUpdateFileList(){"
"const container=document.getElementById('sdFileListContainer');"
"const items=document.getElementById('sdFileItems');"
"const cnt=document.getElementById('sdFileCount');"
"if(!sdUploadQueue.length){container.style.display='none';return;}"
"container.style.display='block';"
"let total=0;sdUploadQueue.forEach(f=>total+=f.size);"
"cnt.textContent=sdUploadQueue.length+' file - '+fmtSz(total);"
"let h='';sdUploadQueue.forEach((f,i)=>{"
"h+='<div style=\"display:flex;justify-content:space-between;align-items:center;padding:3px 0;border-bottom:1px solid #34495e;font-size:0.75em\">';"
"h+='<span style=\"color:#ecf0f1;flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap\">&#9835; '+f.name+'</span>';"
"h+='<span style=\"color:#7f8c8d;margin:0 6px;white-space:nowrap\">'+fmtSz(f.size)+'</span>';"
"h+='<span onclick=\"sdRemoveFile('+i+')\" style=\"color:#e74c3c;cursor:pointer;font-size:1.1em\" title=\"Xoa\">&#10005;</span></div>';"
"});"
"items.innerHTML=h;"
"}"
"function sdRemoveFile(i){sdUploadQueue.splice(i,1);sdUpdateFileList();}"
"function sdClearFiles(){sdUploadQueue=[];sdUpdateFileList();document.getElementById('sdFileInput').value='';}"
"function sdAddFiles(fileList){"
"console.log('sdAddFiles called with', fileList.length, 'files');"
"for(let i=0;i<fileList.length;i++){"
"const f=fileList[i];"
"if(!sdUploadQueue.some(q=>q.name===f.name&&q.size===f.size)){sdUploadQueue.push(f);console.log('Added to queue:', f.name, fmtSz(f.size));}"
"else{console.log('Skipped duplicate:', f.name);}"
"}"
"sdUpdateFileList();"
"console.log('Total in queue:', sdUploadQueue.length);"
"}"
"document.getElementById('sdFileInput').onchange=function(){sdAddFiles(this.files);};"
"document.getElementById('sdFileInput').onclick=(e)=>{e.stopPropagation();};"
"const dz=document.getElementById('sdDropZone');"
"dz.onclick=()=>{document.getElementById('sdFileInput').click();};"
"dz.ondragover=(e)=>{e.preventDefault();dz.style.borderColor='#2ecc71';dz.style.background='rgba(46,204,113,0.08)';};"
"dz.ondragleave=()=>{dz.style.borderColor='#7f8c8d';dz.style.background='#1a252f';};"
"dz.ondrop=(e)=>{e.preventDefault();dz.style.borderColor='#7f8c8d';dz.style.background='#1a252f';if(e.dataTransfer.files.length)sdAddFiles(e.dataTransfer.files);};"
"function sdUploadFile(file,dest,barFile){"
"return new Promise((resolve,reject)=>{"
"const xhr=new XMLHttpRequest();"
"xhr.upload.onprogress=(e)=>{if(e.lengthComputable){const pct=Math.round(e.loaded*100/e.total);barFile.style.width=pct+'%';}};"
"xhr.onload=()=>{try{const d=JSON.parse(xhr.responseText);if(d.status==='ok'){resolve(d);}else{const errMsg=d.detail?(d.error+': '+d.detail):d.error;reject(errMsg||'Server error');}}catch(ex){reject('Parse error: '+ex.message);};};"
"xhr.onerror=()=>{reject('Loi ket noi');};"
"xhr.ontimeout=()=>{reject('Timeout');};"
"xhr.timeout=300000;"
"xhr.open('POST','/sd_upload?path='+encodeURIComponent(dest));"
"xhr.setRequestHeader('Content-Type','application/octet-stream');"
"xhr.send(file);"
"});"
"}"
"document.getElementById('btnSdUpload').onclick=async()=>{"
"try{"
"console.log('Upload button clicked, queue length:', sdUploadQueue.length);"
"if(!sdUploadQueue.length){alert('Chon file truoc!');return;}"
"const files=[...sdUploadQueue];"
"console.log('Starting upload of', files.length, 'files');"
"const prog=document.getElementById('sdUploadProgress');"
"const barAll=document.getElementById('sdUploadBar');"
"const barFile=document.getElementById('sdUploadBarFile');"
"const txt=document.getElementById('sdUploadText');"
"const ttl=document.getElementById('sdUploadTotal');"
"prog.style.display='block';"
"stopSdPoll();"
"let ok=0;let totalBytes=0;let doneBytes=0;"
"files.forEach(f=>totalBytes+=f.size);"
"for(let i=0;i<files.length;i++){"
"const f=files[i];"
"const dest=sdCurrentPath+'/'+f.name;"
"console.log('Uploading file '+(i+1)+':', f.name, 'to', dest);"
"txt.textContent='('+(i+1)+'/'+files.length+') '+f.name;"
"ttl.textContent='Tong: '+fmtSz(doneBytes)+' / '+fmtSz(totalBytes);"
"barFile.style.width='0%';"
"barAll.style.width=Math.round(doneBytes*100/totalBytes)+'%';"
"try{await sdUploadFile(f,dest,barFile);ok++;doneBytes+=f.size;console.log('File uploaded OK:', f.name);}catch(e){console.error('Upload failed:', f.name, e);txt.textContent='Loi: '+f.name;txt.style.color='#e74c3c';const detail=document.createElement('div');detail.textContent=String(e);detail.style.cssText='color:#e74c3c;font-size:0.7em;margin-top:4px;word-break:break-word';if(txt.nextSibling)txt.parentNode.insertBefore(detail,txt.nextSibling);else txt.parentNode.appendChild(detail);break;}"
"}"
"barAll.style.width='100%';barFile.style.width='100%';"
"ttl.textContent='Tong: '+fmtSz(totalBytes);"
"if(ok===files.length){txt.textContent='Thanh cong! '+ok+' file ('+fmtSz(totalBytes)+')';txt.style.color='#2ecc71';console.log('All uploads completed successfully');}"
"sdUploadQueue=[];sdUpdateFileList();"
"setTimeout(()=>{prog.style.display='none';barAll.style.width='0%';barFile.style.width='0%';txt.style.color='#2ecc71';const detail=txt.nextSibling;if(detail&&detail.tagName==='DIV'&&detail.style.fontSize==='0.7em')detail.remove();},ok===files.length?4000:10000);"
"sdLoadDir(sdCurrentPath);"
"startSdPoll();"
"document.getElementById('sdFileInput').value='';"
"}catch(err){console.error('Upload handler error:', err);alert('Loi: '+err.message);}"
"};"
"/* SD Delete */"
"document.getElementById('btnSdDeleteFile').onclick=()=>{"
"if(!sdSelectedFile){document.getElementById('sdDeleteStatus').textContent='Chua chon file!';return;}"
"if(!confirm('Xoa: '+sdSelectedFile+'?'))return;"
"fetch('/sd_delete?path='+encodeURIComponent(sdSelectedFile)).then(r=>r.json()).then(d=>{"
"const status=document.getElementById('sdDeleteStatus');"
"if(d.status==='ok'){status.textContent='Da xoa!';status.style.color='#2ecc71';sdSelectedFile=null;sdLoadDir(sdCurrentPath);}"
"else{const errMsg=d.detail?(d.error+': '+d.detail):d.error;status.textContent='Loi: '+errMsg;status.style.color='#e74c3c';}"
"}).catch(e=>{const status=document.getElementById('sdDeleteStatus');status.textContent='Loi ket noi';status.style.color='#e74c3c';});};"
"/* Mic Recorder */"
"let micRecPollTimer=null;"
"let micRecStartTime=0;"
"let micRecTimerInterval=null;"
"function micRecUpdateTimer(){"
"if(!micRecStartTime)return;"
"const elapsed=Math.floor((Date.now()-micRecStartTime)/1000);"
"const m=String(Math.floor(elapsed/60)).padStart(2,'0');"
"const s=String(elapsed%60).padStart(2,'0');"
"document.getElementById('micRecTimer').textContent=m+':'+s;"
"}"
"document.getElementById('btnMicRecToggle').onclick=()=>{"
"console.log('MicRec: button clicked');"
"document.getElementById('micRecIndicator').textContent='Đang kết nối...';document.getElementById('micRecIndicator').style.color='#f39c12';"
"fetch('/mic_status').then(r=>{console.log('MicRec: /mic_status resp',r.status);return r.json();}).then(d=>{"
"console.log('MicRec: status=',JSON.stringify(d));"
"if(d.recording){"
"console.log('MicRec: stopping...');"
"fetch('/mic_stop').then(r=>r.json()).then(d2=>{"
"console.log('MicRec: stop result=',JSON.stringify(d2));"
"document.getElementById('btnMicRecToggle').textContent='\\u{1F534} Bắt Đầu Ghi';"
"document.getElementById('btnMicRecToggle').style.background='#e74c3c';"
"document.getElementById('micRecIndicator').textContent='Đã dừng ghi';"
"document.getElementById('micRecIndicator').style.color='#2ecc71';"
"document.getElementById('micRecTimer').style.display='none';"
"micRecStartTime=0;"
"if(micRecTimerInterval){clearInterval(micRecTimerInterval);micRecTimerInterval=null;}"
"micRecLoadList();"
"});"
"}else{"
"console.log('MicRec: starting...');"
"fetch('/mic_start').then(r=>{console.log('MicRec: /mic_start resp',r.status);return r.json();}).then(d2=>{"
"console.log('MicRec: start result=',JSON.stringify(d2));"
"if(d2.status==='ok'){"
"document.getElementById('btnMicRecToggle').textContent='\\u{23F9} Dừng Ghi';"
"document.getElementById('btnMicRecToggle').style.background='#c0392b';"
"document.getElementById('micRecIndicator').textContent='\\u{1F534} Đang ghi âm...';"
"document.getElementById('micRecIndicator').style.color='#e74c3c';"
"document.getElementById('micRecTimer').style.display='block';"
"micRecStartTime=Date.now();"
"micRecTimerInterval=setInterval(micRecUpdateTimer,500);"
"}else{"
"document.getElementById('micRecIndicator').textContent='Lỗi: '+(d2.error||'unknown');"
"document.getElementById('micRecIndicator').style.color='#e74c3c';"
"}"
"}).catch(e=>{console.error('MicRec: /mic_start failed',e);document.getElementById('micRecIndicator').textContent='Lỗi kết nối: '+e;document.getElementById('micRecIndicator').style.color='#e74c3c';});"
"}"
"}).catch(e=>{console.error('MicRec: /mic_status failed',e);document.getElementById('micRecIndicator').textContent='Lỗi kết nối: '+e;document.getElementById('micRecIndicator').style.color='#e74c3c';});"
"};"
"function micRecFmtSize(b){return b>1048576?(b/1048576).toFixed(1)+' MB':b>1024?(b/1024).toFixed(0)+' KB':b+' B';}"
"function micRecLoadList(){"
"fetch('/rec_list').then(r=>r.json()).then(d=>{"
"const el=document.getElementById('micRecList');"
"if(!d.files||d.files.length===0){"
"el.innerHTML='<div style=\"color:#7f8c8d;font-size:0.8em;text-align:center\">Chưa có bản ghi</div>';"
"return;}"
"let h='';"
"d.files.forEach(f=>{"
"const nm=f.name.replace('.wav','');"
"h+='<div style=\"padding:6px;border-bottom:1px solid #34495e;display:flex;align-items:center;gap:6px\">';"
"h+='<span onclick=\"sdPlayFile(\\''+f.path.replace(/'/g,\"\\\\\\'\")+'\\')\""
"  style=\"flex:1;color:#ecf0f1;cursor:pointer;font-size:0.8em;overflow:hidden;text-overflow:ellipsis;white-space:nowrap\""
"  title=\"'+f.name+'\">&#9835; '+nm+'</span>';"
"h+='<span style=\"color:#7f8c8d;font-size:0.65em;white-space:nowrap\">'+micRecFmtSize(f.size)+'</span>';"
"h+='<span onclick=\"micRecDelete(\\''+f.path.replace(/'/g,\"\\\\\\'\")+'\\')\""
"  style=\"color:#e74c3c;cursor:pointer;font-size:1em\" title=\"Xóa\">&#10005;</span>';"
"h+='</div>';});"
"el.innerHTML=h;"
"}).catch(()=>{});"
"}"
"function micRecDelete(path){"
"if(!confirm('Xóa bản ghi này?'))return;"
"fetch('/rec_delete?path='+encodeURIComponent(path)).then(r=>r.json()).then(d=>{"
"if(d.status==='ok')micRecLoadList();"
"});"
"}"
"/* ===== Video (AVI) Tab ===== */"
"let aviSelectedFile=null;"
"function loadAviFiles(){"
"document.getElementById('aviStatus').textContent='⏳ Đang tải...';"
"document.getElementById('aviFileList').innerHTML='<div style=\"color:#7f8c8d;text-align:center;padding:20px\">⏳ Đang tải...</div>';"
"fetch('/sd_list?path='+encodeURIComponent('/sdcard')).then(r=>r.json()).then(d=>{"
"if(!d.mounted){document.getElementById('aviStatus').textContent='❌ Thẻ nhớ không có';document.getElementById('aviFileList').innerHTML='';return;}"
"const avis=d.files.filter(f=>!f.dir&&f.name.toLowerCase().endsWith('.avi'));"
"document.getElementById('aviStatus').textContent='✅ SD: '+avis.length+' file AVI';"
"let html='';"
"avis.forEach(f=>{"
"const sz=f.size>1048576?(f.size/1048576).toFixed(1)+'MB':(f.size/1024).toFixed(0)+'KB';"
"html+='<div style=\"padding:7px 8px;cursor:pointer;color:#ecf0f1;border-bottom:1px solid #34495e;display:flex;justify-content:space-between;align-items:center\" onclick=\"aviSelectFile(this,\\''+f.path.replace(/'/g,\"\\\\'\")+'\\')\"><span>🎬 '+f.name+'</span><span style=\"color:#7f8c8d;font-size:0.7em\">'+sz+'</span></div>';"
"});"
"if(avis.length===0)html='<div style=\"color:#7f8c8d;padding:16px;text-align:center\">Không có file AVI</div>';"
"document.getElementById('aviFileList').innerHTML=html;"
"aviSelectedFile=null;"
"}).catch(()=>{document.getElementById('aviStatus').textContent='❌ Lỗi kết nối';});}"
"function aviSelectFile(el,path){"
"document.querySelectorAll('#aviFileList>div').forEach(e=>e.style.background='');"
"el.style.background='#4a235a';"
"aviSelectedFile=path;"
"}"
"document.getElementById('btnAviPlay').onclick=()=>{"
"if(!aviSelectedFile){alert('Chọn file AVI trước!');return;}"
"fetch('/sd_play?path='+encodeURIComponent(aviSelectedFile)).then(r=>r.json()).then(d=>{"
"document.getElementById('aviStatus').textContent=d.status==='ok'?'▶ Đang phát: '+aviSelectedFile.split('/').pop():'❌ Lỗi phát file';"
"}).catch(()=>{});};"
"document.getElementById('btnAviDelete').onclick=()=>{"
"if(!aviSelectedFile){document.getElementById('aviDeleteStatus').textContent='Chọn file trước!';return;}"
"if(!confirm('Xóa file: '+aviSelectedFile.split('/').pop()+'?'))return;"
"fetch('/sd_delete?path='+encodeURIComponent(aviSelectedFile)).then(r=>r.json()).then(d=>{"
"const st=document.getElementById('aviDeleteStatus');"
"if(d.status==='ok'){st.textContent='✅ Đã xóa!';st.style.color='#2ecc71';aviSelectedFile=null;loadAviFiles();}"
"else{st.textContent='❌ Lỗi: '+(d.error||d.msg||'');st.style.color='#e74c3c';}"
"setTimeout(()=>{st.textContent='';},3000);"
"}).catch(()=>{document.getElementById('aviDeleteStatus').textContent='❌ Lỗi kết nối';});};"
"document.getElementById('btnAviUpload').onclick=async()=>{"
"const files=[...document.getElementById('aviFileInput').files];"
"if(!files.length){alert('Chọn file AVI trước!');return;}"
"const prog=document.getElementById('aviUploadProgress');"
"const bar=document.getElementById('aviUploadBar');"
"const txt=document.getElementById('aviUploadText');"
"prog.style.display='block';let ok=0;"
"for(let i=0;i<files.length;i++){"
"const f=files[i];"
"txt.textContent='Uploading '+f.name+' ('+(i+1)+'/'+files.length+')';"
"const dest='/sdcard/'+f.name;"
"try{"
"await new Promise((res,rej)=>{"
"const xhr=new XMLHttpRequest();"
"xhr.upload.onprogress=e=>{if(e.lengthComputable)bar.style.width=Math.round(e.loaded/e.total*100)+'%';};"
"xhr.onload=()=>xhr.status===200?res():rej(xhr.statusText);"
"xhr.onerror=()=>rej('network error');"
"xhr.open('POST','/sd_upload?path='+encodeURIComponent(dest));"
"xhr.setRequestHeader('Content-Type','application/octet-stream');"
"xhr.send(f);"
"});ok++;"
"}catch(e){alert('Lỗi upload '+f.name+': '+e);}"
"}"
"txt.textContent=ok+'/'+files.length+' file OK';bar.style.width='100%';"
"setTimeout(()=>{prog.style.display='none';bar.style.width='0%';},3000);"
"document.getElementById('aviFileInput').value='';"
"loadAviFiles();};"
"/* ===== Audio/System Tab ===== */"
"let audioSelectedFile=null;"
"function loadAudioFiles(){"
"document.getElementById('audioStatus').textContent='⏳ Đang tải...';"
"document.getElementById('audioFileList').innerHTML='<div style=\"color:#7f8c8d;text-align:center;padding:20px\">⏳ Đang tải...</div>';"
"fetch('/sd_list?path='+encodeURIComponent('/sdcard')).then(r=>r.json()).then(d=>{"
"if(!d.mounted){document.getElementById('audioStatus').textContent='❌ Thẻ nhớ không có';document.getElementById('audioFileList').innerHTML='';return;}"
"const exts=['.mp3','.ogg','.wav','.avi'];"
"const audios=d.files.filter(f=>!f.dir&&exts.some(e=>f.name.toLowerCase().endsWith(e)));"
"document.getElementById('audioStatus').textContent='✅ SD: '+audios.length+' file';"
"let html='';"
"audios.forEach(f=>{"
"const sz=f.size>1048576?(f.size/1048576).toFixed(1)+'MB':(f.size/1024).toFixed(0)+'KB';"
"const ico=f.name.toLowerCase().endsWith('.avi')?'🎬':'🎵';"
"html+='<div style=\"padding:7px 8px;cursor:pointer;color:#ecf0f1;border-bottom:1px solid #34495e;display:flex;justify-content:space-between;align-items:center\" onclick=\"audioSelectFile(this,\\''+f.path.replace(/'/g,\"\\\\'\")+'\\')\"><span>'+ico+' '+f.name+'</span><span style=\"color:#7f8c8d;font-size:0.7em\">'+sz+'</span></div>';"
"});"
"if(audios.length===0)html='<div style=\"color:#7f8c8d;padding:16px;text-align:center\">Không có file</div>';"
"document.getElementById('audioFileList').innerHTML=html;"
"audioSelectedFile=null;"
"}).catch(()=>{document.getElementById('audioStatus').textContent='❌ Lỗi kết nối';});}"
"function audioSelectFile(el,path){"
"document.querySelectorAll('#audioFileList>div').forEach(e=>e.style.background='');"
"el.style.background='#0e3d35';"
"audioSelectedFile=path;"
"}"
"document.getElementById('btnAudioPlay').onclick=()=>{"
"if(!audioSelectedFile){alert('Chọn file trước!');return;}"
"fetch('/sd_play?path='+encodeURIComponent(audioSelectedFile)).then(r=>r.json()).then(d=>{"
"document.getElementById('audioStatus').textContent=d.status==='ok'?'▶ Đang phát: '+audioSelectedFile.split('/').pop():'❌ Lỗi phát file';"
"}).catch(()=>{});};"
"document.getElementById('btnAudioDelete').onclick=()=>{"
"if(!audioSelectedFile){document.getElementById('audioDeleteStatus').textContent='Chọn file trước!';return;}"
"if(!confirm('Xóa file: '+audioSelectedFile.split('/').pop()+'?'))return;"
"fetch('/sd_delete?path='+encodeURIComponent(audioSelectedFile)).then(r=>r.json()).then(d=>{"
"const st=document.getElementById('audioDeleteStatus');"
"if(d.status==='ok'){st.textContent='✅ Đã xóa!';st.style.color='#2ecc71';audioSelectedFile=null;loadAudioFiles();}"
"else{st.textContent='❌ Lỗi: '+(d.error||d.msg||'');st.style.color='#e74c3c';}"
"setTimeout(()=>{st.textContent='';},3000);"
"}).catch(()=>{document.getElementById('audioDeleteStatus').textContent='❌ Lỗi kết nối';});};"
"document.getElementById('btnAudioUpload').onclick=async()=>{"
"const files=[...document.getElementById('audioFileInput').files];"
"if(!files.length){alert('Chọn file trước!');return;}"
"const prog=document.getElementById('audioUploadProgress');"
"const bar=document.getElementById('audioUploadBar');"
"const txt=document.getElementById('audioUploadText');"
"prog.style.display='block';let ok=0;"
"for(let i=0;i<files.length;i++){"
"const f=files[i];"
"txt.textContent='Uploading '+f.name+' ('+(i+1)+'/'+files.length+')';"
"const dest='/sdcard/'+f.name;"
"try{"
"await new Promise((res,rej)=>{"
"const xhr=new XMLHttpRequest();"
"xhr.upload.onprogress=e=>{if(e.lengthComputable)bar.style.width=Math.round(e.loaded/e.total*100)+'%';};"
"xhr.onload=()=>xhr.status===200?res():rej(xhr.statusText);"
"xhr.onerror=()=>rej('network error');"
"xhr.open('POST','/sd_upload?path='+encodeURIComponent(dest));"
"xhr.setRequestHeader('Content-Type','application/octet-stream');"
"xhr.send(f);"
"});ok++;"
"}catch(e){alert('Lỗi upload '+f.name+': '+e);}"
"}"
"txt.textContent=ok+'/'+files.length+' file OK';bar.style.width='100%';"
"setTimeout(()=>{prog.style.display='none';bar.style.width='0%';},3000);"
"document.getElementById('audioFileInput').value='';"
"loadAudioFiles();};"
"/* Sleep Timer & Power Save */"
"function loadSleepConfig(){"
"fetch('/get_sleep_config').then(r=>r.json()).then(d=>{"
"document.getElementById('sleepSec').value=d.sleep;"
"document.getElementById('shutdownSec').value=d.shutdown;"
"document.getElementById('musicPowerSave').checked=d.power_save==1;"
"}).catch(()=>{});}"
"loadSleepConfig();"
"document.getElementById('btnSaveSleep').onclick=()=>{"
"const ss=document.getElementById('sleepSec').value;"
"const sd=document.getElementById('shutdownSec').value;"
"fetch('/sleep_config?sleep='+ss+'&shutdown='+sd).then(r=>r.json()).then(d=>{"
"if(d.ok){document.getElementById('sleepStatus').textContent='Đã lưu! Sleep='+d.sleep+'s, Shutdown='+d.shutdown+'s';document.getElementById('sleepStatus').style.color='#2ecc71';}"
"else{document.getElementById('sleepStatus').textContent='Lỗi!';document.getElementById('sleepStatus').style.color='#e74c3c';}"
"setTimeout(()=>{document.getElementById('sleepStatus').textContent='';},3000);"
"});};"
"document.getElementById('musicPowerSave').onchange=()=>{"
"const on=document.getElementById('musicPowerSave').checked?1:0;"
"fetch('/music_powersave?on='+on).then(r=>r.json()).then(d=>{"
"console.log('Power save:',d.power_save);"
"});};"
"document.getElementById('btnCfgExport').onclick=()=>{fetch('/config_json').then(r=>r.text()).then(t=>{document.getElementById('cfgJsonArea').value=t;document.getElementById('cfgStatus').textContent='\\u2705 \\u0110\\u00e3 xu\\u1ea5t c\\u1ea5u h\\u00ecnh!';document.getElementById('cfgStatus').style.color='#2ecc71';setTimeout(()=>{document.getElementById('cfgStatus').textContent='';},3000);}).catch(()=>{document.getElementById('cfgStatus').textContent='\\u274c L\\u1ed7i xu\\u1ea5t!';document.getElementById('cfgStatus').style.color='#e74c3c';});};"
"document.getElementById('btnCfgImport').onclick=()=>{const json=document.getElementById('cfgJsonArea').value;if(!json.trim()){document.getElementById('cfgStatus').textContent='\\u274c Vui l\\u00f2ng paste JSON v\\u00e0o \\u00f4 tr\\u01b0\\u1edbc!';document.getElementById('cfgStatus').style.color='#e74c3c';return;}fetch('/config_json',{method:'POST',body:json,headers:{'Content-Type':'application/json'}}).then(r=>r.text().then(t=>({ok:r.ok,t}))).then(({ok,t})=>{document.getElementById('cfgStatus').textContent=t;document.getElementById('cfgStatus').style.color=ok?'#2ecc71':'#e74c3c';if(ok){loadSleepConfig();}setTimeout(()=>{document.getElementById('cfgStatus').textContent='';},3000);}).catch(()=>{document.getElementById('cfgStatus').textContent='\\u274c L\\u1ed7i nh\\u1eadp!';document.getElementById('cfgStatus').style.color='#e74c3c';});};"
"/* Chat AI Functions */"
"function addChatBubble(role,text){"
"const m=document.getElementById('chatMessages');"
"const d=document.createElement('div');"
"if(role==='user'){d.style.cssText='background:#9b59b6;align-self:flex-end;max-width:75%;padding:10px;border-radius:12px 12px 2px 12px;color:#fff;word-wrap:break-word';}else if(role==='assistant'){d.style.cssText='background:#3498db;align-self:flex-start;max-width:75%;padding:10px;border-radius:12px 12px 12px 2px;color:#fff;word-wrap:break-word';}else{d.style.cssText='background:#34495e;align-self:center;max-width:85%;padding:8px;border-radius:8px;color:#95a5a6;font-size:0.85em;text-align:center;font-style:italic';}"
"d.textContent=text;"
"m.appendChild(d);"
"m.scrollTop=m.scrollHeight;}"
"function loadChatHistory(){"
"fetch('/chat_history').then(r=>r.json()).then(d=>{"
"const m=document.getElementById('chatMessages');"
"m.innerHTML='';"
"if(Array.isArray(d)&&d.length>0){d.forEach(msg=>addChatBubble(msg.role,msg.content));}else{addChatBubble('system','Chưa có lịch sử chat. Hãy bắt đầu trò chuyện!');}"
"}).catch(e=>{addChatBubble('system','Lỗi tải lịch sử: '+e);});}"
"function sendChatMessage(){"
"const inp=document.getElementById('chatInput');"
"const msg=inp.value.trim();"
"if(!msg)return;"
"addChatBubble('user',msg);"
"inp.value='';"
"document.getElementById('chatStatus').textContent='Đang gửi...';"
"fetch('/chat_send',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({message:msg})}).then(r=>r.json()).then(d=>{"
"document.getElementById('chatStatus').textContent=d.ok?'✓ Đã gửi, đợi phản hồi...':'Lỗi: '+d.error;"
"if(d.ok){"
"setTimeout(()=>{"
"fetch('/chat_history').then(r=>r.json()).then(hist=>{"
"if(hist.length>0){const last=hist[hist.length-1];if(last.role==='assistant'){addChatBubble('assistant',last.content);}}"
"document.getElementById('chatStatus').textContent='';"
"}).catch(e=>{document.getElementById('chatStatus').textContent='Lỗi tải phản hồi';});"
"},2000);"
"}else{setTimeout(()=>document.getElementById('chatStatus').textContent='',2000);}"
"}).catch(e=>{"
"document.getElementById('chatStatus').textContent='Lỗi kết nối';"
"setTimeout(()=>document.getElementById('chatStatus').textContent='',2000);});}"
"/* === Alarm & Schedule === */"
"function loadAlarmMusicList(){"
"fetch('/sd_list?path='+encodeURIComponent('/sdcard')).then(r=>r.json()).then(d=>{"
"const sel=document.getElementById('alarmMusic');"
"sel.innerHTML='<option value=\"\">-- Chọn nhạc --</option>';"
"if(d.mounted&&d.files){"
"function addFiles(files){"
"files.forEach(f=>{"
"if(!f.dir&&(f.name.endsWith('.mp3')||f.name.endsWith('.wav')||f.name.endsWith('.ogg')||f.name.endsWith('.avi'))){"
"const opt=document.createElement('option');opt.value=f.path;opt.textContent='♪ '+f.name;sel.appendChild(opt);"
"}"
"});"
"}"
"addFiles(d.files);"
"}"
"}).catch(()=>{});}"
"function addAlarm(){"
"const time=document.getElementById('alarmTime').value;"
"if(!time){alert('Chọn giờ báo thức!');return;}"
"const repeat=document.getElementById('alarmRepeat').value;"
"const music=document.getElementById('alarmMusic').value;"
"if(!music){alert('Chọn nhạc báo thức!');return;}"
"const musicName=document.getElementById('alarmMusic').selectedOptions[0].textContent;"
"const body=JSON.stringify({type:'alarm',time:time,repeat:repeat,music:music,music_name:musicName,enabled:true});"
"fetch('/alarm_add',{method:'POST',headers:{'Content-Type':'application/json'},body:body}).then(r=>r.json()).then(d=>{"
"if(d.ok){showAlarmStatus('✅ Đã thêm báo thức '+time);loadAlarms();}else{showAlarmStatus('❌ '+d.error);}"
"}).catch(()=>showAlarmStatus('❌ Lỗi kết nối'));}"
"function addSchedule(){"
"const time=document.getElementById('schedTime').value;"
"if(!time){alert('Chọn giờ hẹn!');return;}"
"const repeat=document.getElementById('schedRepeat').value;"
"const msg=document.getElementById('schedMessage').value.trim();"
"if(!msg){alert('Nhập tin nhắn!');return;}"
"const body=JSON.stringify({type:'schedule',time:time,repeat:repeat,message:msg,enabled:true});"
"fetch('/alarm_add',{method:'POST',headers:{'Content-Type':'application/json'},body:body}).then(r=>r.json()).then(d=>{"
"if(d.ok){showAlarmStatus('✅ Đã thêm hẹn giờ '+time);loadAlarms();document.getElementById('schedMessage').value='';}else{showAlarmStatus('❌ '+d.error);}"
"}).catch(()=>showAlarmStatus('❌ Lỗi kết nối'));}"
"function loadAlarms(){"
"fetch('/alarm_list').then(r=>r.json()).then(d=>{"
"const list=document.getElementById('alarmList');"
"if(!d.alarms||!d.alarms.length){list.innerHTML='<div style=\"color:#7f8c8d;text-align:center;padding:12px\">Chưa có hẹn giờ nào</div>';return;}"
"let h='';"
"d.alarms.forEach((a,i)=>{"
"const isAlarm=a.type==='alarm';"
"const color=isAlarm?'#e67e22':'#3498db';"
"const icon=isAlarm?'🔔':'📨';"
"const repeatText={'once':'Một lần','daily':'Hàng ngày','weekday':'T2-T6','weekend':'T7-CN'};"
"h+='<div style=\"display:flex;align-items:center;padding:8px;margin-bottom:6px;background:#1a252f;border-radius:6px;border-left:3px solid '+color+'\">';"
"h+='<div style=\"flex:1\">';"
"h+='<div style=\"font-size:1.2em;font-weight:bold;color:'+color+'\">'+icon+' '+a.time+'</div>';"
"h+='<div style=\"font-size:0.75em;color:#7f8c8d;margin-top:2px\">'+(repeatText[a.repeat]||a.repeat);"
"if(isAlarm){h+=' | '+((a.music_name||'').replace('♪ ',''));}"
"else{h+=' | \\\"'+a.message+'\\\"';}"
"h+='</div></div>';"
"h+='<label style=\"margin:0 8px;cursor:pointer\"><input type=\"checkbox\" '+(a.enabled?'checked':'')+' onchange=\"toggleAlarm('+i+',this.checked)\" style=\"width:18px;height:18px\"></label>';"
"h+='<span onclick=\"deleteAlarm('+i+')\" style=\"color:#e74c3c;cursor:pointer;font-size:1.2em;padding:4px\" title=\"Xóa\">🗑</span>';"
"h+='</div>';"
"});"
"list.innerHTML=h;"
"}).catch(()=>{});}"
"function toggleAlarm(idx,en){"
"fetch('/alarm_toggle?idx='+idx+'&enabled='+(en?1:0)).then(r=>r.json()).then(d=>{"
"if(d.ok){showAlarmStatus(en?'&#x2705; Đã bật':'&#x23F8; Đã tắt');}loadAlarms();"
"}).catch(()=>showAlarmStatus('&#x274C; Lỗi'));}"
"function deleteAlarm(idx){"
"if(!confirm('Xóa hẹn giờ này?'))return;"
"fetch('/alarm_delete?idx='+idx).then(r=>r.json()).then(d=>{"
"if(d.ok){showAlarmStatus('&#x1F5D1; Đã xóa');loadAlarms();}else{showAlarmStatus('&#x274C; '+d.error);}"
"}).catch(()=>showAlarmStatus('&#x274C; Lỗi'));}"
"function showAlarmStatus(msg){const s=document.getElementById('alarmStatus');s.textContent=msg;setTimeout(()=>s.textContent='',3000);}"
"/* Radio Player */"
"let radioPollTimer=null;"
"document.getElementById('btnRadioPlay').onclick=()=>{const sta=parseInt(document.getElementById('radioStations').querySelector('.radio-station.active')?.getAttribute('data-id')||'0');fetch('/radio_play?station='+sta,{method:'POST'}).then(r=>r.json()).then(d=>{if(d.ok)startRadioPoll();}).catch(()=>{});};"
"document.getElementById('btnRadioStop').onclick=()=>{fetch('/radio_stop',{method:'POST'});stopRadioPoll();document.getElementById('radioStationName').textContent='Đã dừng';document.getElementById('radioState').textContent='⏹ Stopped';};"
"document.getElementById('btnRadioNext').onclick=()=>{fetch('/radio_next',{method:'POST'});};"
"document.getElementById('btnRadioPrev').onclick=()=>{fetch('/radio_prev',{method:'POST'});};"
"document.getElementById('radioVolume').oninput=(e)=>{const v=e.target.value;document.getElementById('radioVolVal').textContent=parseFloat(v).toFixed(1)+'x';fetch('/radio_volume?gain='+v,{method:'POST'});};"
"function loadRadioStatus(){"
"fetch('/radio_status').then(r=>r.json()).then(d=>{"
"if(d.ok){"
"document.getElementById('radioStationName').textContent=d.station_name;"
"document.getElementById('radioState').textContent=d.state==='playing'?'▶️ Playing':d.state==='connecting'?'🔗 Connecting':d.state==='buffering'?'⏳ Buffering':'⏹ Stopped';"
"document.getElementById('radioVolume').value=d.volume_gain;"
"document.getElementById('radioVolVal').textContent=d.volume_gain.toFixed(1)+'x';"
"let html='';"
"d.stations.forEach(st=>{"
"const active=st.id===d.station?' radio-station active':' radio-station';"
"html+='<div class=\"'+active+'\" data-id=\"'+st.id+'\" style=\"padding:8px;cursor:pointer;background:'+(st.id===d.station?'#e74c3c':'#34495e')+';border-radius:4px;margin-bottom:4px;transition:all 0.2s\" onclick=\"playRadioStation('+st.id+')\">'+st.name+'</div>';"
"});"
"document.getElementById('radioStations').innerHTML=html;"
"}"
"}).catch(()=>{});"
"}"
"function playRadioStation(id){"
"fetch('/radio_play?station='+id,{method:'POST'}).then(r=>r.json()).then(d=>{if(d.ok){loadRadioStatus();startRadioPoll();}}).catch(()=>{});"
"}"
"function startRadioPoll(){stopRadioPoll();radioPollTimer=setInterval(()=>{"
"fetch('/radio_status').then(r=>r.json()).then(d=>{"
"if(d.ok){"
"document.getElementById('radioStationName').textContent=d.station_name;"
"document.getElementById('radioState').textContent=d.state==='playing'?'▶️ Playing':d.state==='connecting'?'🔗 Connecting':d.state==='buffering'?'⏳ Buffering':d.state==='error'?'❌ Error':'⏹ Stopped';"
"document.querySelectorAll('.radio-station').forEach((el,idx)=>{el.style.background=idx===d.station?'#e74c3c':'#34495e';el.className=idx===d.station?'radio-station active':'radio-station';});"
"if(d.state==='stopped'||d.state==='error')stopRadioPoll();"
"}"
"}).catch(()=>{});},1000);}"
"function stopRadioPoll(){if(radioPollTimer){clearInterval(radioPollTimer);radioPollTimer=null;}}"
"/* Album photo viewer */"
"var albumCurrentPath='/sdcard',albumImages=[],albumLightboxIdx=0,albumSlideshowTimer=null;"
"function albumEscHtml(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}"
"function loadAlbumDir(path){"
"albumCurrentPath=path;"
"document.getElementById('albumStatus').textContent='&#x1F4C2; '+path;"
"document.getElementById('albumGrid').innerHTML='<div style=\"grid-column:1/-1;text-align:center;padding:20px;color:#7f8c8d\">&#x23F3; &#x110;ang t&#x1EA3;i...</div>';"
"fetch('/img_list?path='+encodeURIComponent(path)).then(function(r){return r.json();}).then(function(d){"
"if(!d.mounted){document.getElementById('albumStatus').textContent='&#x274C; Kh\xf4ng c\xf3 th\u1ebb nh\u1edb';document.getElementById('albumGrid').innerHTML='';return;}"
"albumImages=d.files.filter(function(f){return f.img;});"
"document.getElementById('albumStatus').textContent='&#x1F4C2; '+path+' | '+albumImages.length+' \u1ea3nh';"
"var h='';"
"d.files.forEach(function(f){"
"if(f.dir){"
"h+='<div data-albumpath='+JSON.stringify(f.path)+' onclick=\"loadAlbumDir(this.dataset.albumpath)\" style=\"aspect-ratio:1;background:#2c3e50;border-radius:8px;cursor:pointer;display:flex;flex-direction:column;align-items:center;justify-content:center;border:1px solid #34495e;font-size:0.7em;color:#3498db;padding:4px;gap:4px\"><span style=\"font-size:1.8em\">&#x1F4C1;</span><span style=\"word-break:break-all;text-align:center\">'+albumEscHtml(f.name)+'</span></div>';"
"}else{"
"var idx=albumImages.indexOf(f);"
"h+='<div onclick=\"albumOpenLightbox('+idx+')\" style=\"aspect-ratio:1;background:#1a252f;border-radius:8px;cursor:pointer;overflow:hidden;border:1px solid #34495e;position:relative\"><img loading=\"lazy\" src=\"/img_serve?path='+encodeURIComponent(f.path)+'\" style=\"width:100%;height:100%;object-fit:cover;display:block\"><div style=\"position:absolute;bottom:0;left:0;right:0;background:rgba(0,0,0,0.5);color:#ecf0f1;font-size:0.6em;padding:2px 4px;overflow:hidden;white-space:nowrap;text-overflow:ellipsis\">'+albumEscHtml(f.name)+'</div></div>';"
"}"
"});"
"if(!h)h='<div style=\"grid-column:1/-1;text-align:center;padding:20px;color:#7f8c8d\">Kh\xf4ng c\xf3 \u1ea3nh n\xe0o</div>';"
"document.getElementById('albumGrid').innerHTML=h;"
"}).catch(function(){document.getElementById('albumStatus').textContent='&#x274C; L\u1ed7i k\u1ebft n\u1ed1i';document.getElementById('albumGrid').innerHTML='';});}"
"function albumOpenLightbox(idx){"
"if(!albumImages.length)return;"
"albumLightboxIdx=Math.max(0,Math.min(idx,albumImages.length-1));"
"document.getElementById('albumLightbox').style.display='flex';"
"albumShowLightboxImg();}"
"function albumShowLightboxImg(){"
"var f=albumImages[albumLightboxIdx];"
"if(!f)return;"
"document.getElementById('albumLightboxImg').src='/img_serve?path='+encodeURIComponent(f.path);"
"document.getElementById('albumLightboxCaption').textContent=(albumLightboxIdx+1)+'/'+albumImages.length+' \u2014 '+f.name;}"
"function startAlbumSlideshow(){"
"if(!albumImages.length){alert('Kh\xf4ng c\xf3 \u1ea3nh!');return;}"
"var iv=parseInt(document.getElementById('albumInterval').value)||3000;"
"albumOpenLightbox(0);"
"if(albumSlideshowTimer)clearInterval(albumSlideshowTimer);"
"albumSlideshowTimer=setInterval(function(){albumLightboxIdx=(albumLightboxIdx+1)%albumImages.length;albumShowLightboxImg();},iv);"
"document.getElementById('btnAlbumSlideshow').style.display='none';"
"document.getElementById('btnAlbumSlideshowStop').style.display='block';}"
"function stopAlbumSlideshow(){"
"if(albumSlideshowTimer){clearInterval(albumSlideshowTimer);albumSlideshowTimer=null;}"
"document.getElementById('btnAlbumSlideshow').style.display='block';"
"document.getElementById('btnAlbumSlideshowStop').style.display='none';}"
"document.getElementById('btnLbClose').onclick=function(){document.getElementById('albumLightbox').style.display='none';stopAlbumSlideshow();};"
"document.getElementById('btnLbPrev').onclick=function(){albumLightboxIdx=(albumLightboxIdx-1+albumImages.length)%albumImages.length;albumShowLightboxImg();};"
"document.getElementById('btnLbNext').onclick=function(){albumLightboxIdx=(albumLightboxIdx+1)%albumImages.length;albumShowLightboxImg();};"
"document.getElementById('btnAlbumSlideshow').onclick=startAlbumSlideshow;"
"document.getElementById('btnAlbumSlideshowStop').onclick=stopAlbumSlideshow;"
"document.getElementById('btnAlbumToDisplay').addEventListener('click',function(){"
"var iv=parseInt(document.getElementById('albumInterval').value)||0;"
"fetch('/album/display?action=start&index=0&interval='+iv).then(function(r){return r.json();}).then(function(d){"
"document.getElementById('albumDispStatus').textContent='#'+(d.index+1)+'/'+d.count;}).catch(function(){});});"
"document.getElementById('btnAlbumDispStop').addEventListener('click',function(){"
"fetch('/album/display?action=stop').then(function(r){return r.json();}).then(function(d){"
"document.getElementById('albumDispStatus').textContent='D\u1eebng';}).catch(function(){});});"
"document.getElementById('btnAlbumDispNext').addEventListener('click',function(){"
"fetch('/album/display?action=next').then(function(r){return r.json();}).then(function(d){"
"document.getElementById('albumDispStatus').textContent='#'+(d.index+1)+'/'+d.count;}).catch(function(){});});"
"document.getElementById('btnAlbumDispPrev').addEventListener('click',function(){"
"fetch('/album/display?action=prev').then(function(r){return r.json();}).then(function(d){"
"document.getElementById('albumDispStatus').textContent='#'+(d.index+1)+'/'+d.count;}).catch(function(){});});"
"document.getElementById('btnAlbumRefresh').onclick=function(){loadAlbumDir(albumCurrentPath);};"
"document.getElementById('btnAlbumBack').onclick=function(){"
"if(albumCurrentPath==='/sdcard')return;"
"var p=albumCurrentPath.substring(0,albumCurrentPath.lastIndexOf('/'));"
"loadAlbumDir(p||'/sdcard');};"
"document.getElementById('btnAlbumUpload').onclick=function(){document.getElementById('albumFileInput').click();};"
"document.getElementById('albumFileInput').addEventListener('change',function(){"
"var files=this.files;if(!files.length)return;"
"var prog=document.getElementById('albumUploadProgress');"
"var bar=document.getElementById('albumUploadBar');"
"var nm=document.getElementById('albumUploadName');"
"prog.style.display='block';var i=0;"
"function albumNext(){"
"if(i>=files.length){prog.style.display='none';bar.style.width='0%';loadAlbumDir(albumCurrentPath);return;}"
"var f=files[i];nm.textContent=f.name+' ('+(i+1)+'/'+files.length+')';"
"bar.style.width=Math.round(i*100/files.length)+'%';"
"var xhr=new XMLHttpRequest();"
"xhr.upload.onprogress=function(e){if(e.lengthComputable)bar.style.width=Math.round((i+e.loaded/e.total)*100/files.length)+'%';};"
"xhr.onload=function(){i++;albumNext();};"
"xhr.onerror=function(){i++;albumNext();};"
"xhr.open('POST','/sd_upload?path='+encodeURIComponent(albumCurrentPath+'/'+f.name));"
"xhr.setRequestHeader('Content-Type','application/octet-stream');"
"xhr.send(f);}"
"albumNext();this.value='';});"
"</script>"
"</body></html>";

// Helper function to get query parameter value
static esp_err_t get_query_param(httpd_req_t *req, const char *key, char *value, size_t value_len) {
    size_t buf_len = httpd_req_get_url_query_len(req) + 1;
    if (buf_len > 1) {
        char *buf = malloc(buf_len);
        if (!buf) return ESP_ERR_NO_MEM;
        
        if (httpd_req_get_url_query_str(req, buf, buf_len) == ESP_OK) {
            if (httpd_query_key_value(buf, key, value, value_len) == ESP_OK) {
                free(buf);
                return ESP_OK;
            }
        }
        free(buf);
    }
    return ESP_FAIL;
}

// URL decode %XX sequences in-place
static void url_decode_in_place(char *str) {
    char *src = str, *dst = str;
    while (*src) {
        if (*src == '%' && src[1] && src[2]) {
            char hex[3] = { src[1], src[2], 0 };
            char *end;
            long val = strtol(hex, &end, 16);
            if (end == hex + 2) {
                *dst++ = (char)val;
                src += 3;
                continue;
            }
        } else if (*src == '+') {
            *dst++ = ' ';
            src++;
            continue;
        }
        *dst++ = *src++;
    }
    *dst = '\0';
}

static int get_query_param_int(httpd_req_t *req, const char *key, int default_val) {
    char value[16];
    if (get_query_param(req, key, value, sizeof(value)) == ESP_OK) {
        return atoi(value);
    }
    return default_val;
}

// Handler for root page
static esp_err_t root_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html_content, strlen(html_content));
    return ESP_OK;
}

// Handler for setting sleep config
static esp_err_t sleep_config_handler(httpd_req_t *req) {
    char val[16];
    int sleep_sec = -2, shutdown_sec = -2;  // -2 = not provided
    
    if (get_query_param(req, "sleep", val, sizeof(val)) == ESP_OK) {
        sleep_sec = atoi(val);
    }
    if (get_query_param(req, "shutdown", val, sizeof(val)) == ESP_OK) {
        shutdown_sec = atoi(val);
    }
    
    if (sleep_sec != -2 || shutdown_sec != -2) {
        // Get current values first
        int cur_sleep, cur_shutdown;
        get_sleep_config(&cur_sleep, &cur_shutdown);
        if (sleep_sec != -2) cur_sleep = sleep_sec;
        if (shutdown_sec != -2) cur_shutdown = shutdown_sec;
        set_sleep_config(cur_sleep, cur_shutdown);
        
        char json[96];
        snprintf(json, sizeof(json), "{\"ok\":1,\"sleep\":%d,\"shutdown\":%d}", cur_sleep, cur_shutdown);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, json);
    } else {
        httpd_resp_sendstr(req, "{\"ok\":0,\"err\":\"no params\"}");
    }
    return ESP_OK;
}

// Handler for getting sleep config
static esp_err_t get_sleep_config_handler(httpd_req_t *req) {
    int sleep_sec, shutdown_sec;
    get_sleep_config(&sleep_sec, &shutdown_sec);
    int ps = get_music_power_save();
    
    char json[128];
    snprintf(json, sizeof(json), "{\"sleep\":%d,\"shutdown\":%d,\"power_save\":%d}", 
             sleep_sec, shutdown_sec, ps);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// Handler for music power save toggle
static esp_err_t music_powersave_handler(httpd_req_t *req) {
    char val[8];
    if (get_query_param(req, "on", val, sizeof(val)) == ESP_OK) {
        set_music_power_save(atoi(val));
    }
    int ps = get_music_power_save();
    char json[48];
    snprintf(json, sizeof(json), "{\"power_save\":%d}", ps);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    return ESP_OK;
}

// ====== Music streaming handlers ======
static esp_err_t music_search_handler(httpd_req_t *req) {
    char song[128] = {0};
    char artist[128] = {0};
    get_query_param(req, "song", song, sizeof(song));
    get_query_param(req, "artist", artist, sizeof(artist));
    url_decode_in_place(song);
    url_decode_in_place(artist);
    
    if (strlen(song) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing 'song' parameter");
        return ESP_FAIL;
    }
    
    ESP_LOGI(TAG, "Music search: song='%s' artist='%s'", song, artist);
    // Stop SD player if running before streaming
    SdPlayer_Stop();
    int ok = StreamPlayer_SearchAndPlay(song, artist);
    
    httpd_resp_set_type(req, "application/json");
    if (ok) {
        httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    } else {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"msg\":\"Search failed\"}");
    }
    return ESP_OK;
}

static esp_err_t music_stop_handler(httpd_req_t *req) {
    StreamPlayer_Stop();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t music_status_handler(httpd_req_t *req) {
    int state = StreamPlayer_GetState();
    const char* title = StreamPlayer_GetTitle();
    const char* artist = StreamPlayer_GetArtist();
    const char* status = StreamPlayer_GetStatusText();
    const char* lyric = StreamPlayer_GetCurrentLyricText();
    int64_t time_ms = StreamPlayer_GetPlayTimeMs();
    int lyric_idx = StreamPlayer_GetCurrentLyricIndex();
    int lyric_count = StreamPlayer_GetLyricCount();
    
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "state", state);
    cJSON_AddStringToObject(root, "title", title ? title : "");
    cJSON_AddStringToObject(root, "artist", artist ? artist : "");
    cJSON_AddStringToObject(root, "status", status ? status : "");
    cJSON_AddNumberToObject(root, "time_ms", (double)time_ms);
    cJSON_AddStringToObject(root, "lyric", lyric ? lyric : "");
    cJSON_AddNumberToObject(root, "lyric_idx", lyric_idx);
    cJSON_AddNumberToObject(root, "lyric_count", lyric_count);
    
    char *json_str = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json_str ? json_str : "{}");
    cJSON_free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t music_server_handler(httpd_req_t *req) {
    char url[256] = {0};
    
    // If no URL param -> return current server URL (GET query)
    if (get_query_param(req, "url", url, sizeof(url)) != ESP_OK || strlen(url) == 0) {
        // Return current server URL
        const char* current = StreamPlayer_GetServerUrl();
        char resp[300];
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"url\":\"%s\"}", current ? current : "");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, resp);
        return ESP_OK;
    }
    
    // URL decode (encodeURIComponent encodes : and /)
    url_decode_in_place(url);
    
    // Mask first 12 chars for privacy
    char masked_url[300];
    int url_len = strlen(url);
    if (url_len > 12) {
        snprintf(masked_url, sizeof(masked_url), "************%s", url + 12);
    } else {
        strncpy(masked_url, "***", sizeof(masked_url) - 1);
        masked_url[sizeof(masked_url) - 1] = '\0';
    }
    ESP_LOGI(TAG, "Set music server URL: %s", masked_url);
    StreamPlayer_SetServerUrl(url);  // Also saves to NVS
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

// Server URL 2: save/load from NVS only (for quick switching)
static esp_err_t music_server2_handler(httpd_req_t *req) {
    char url[256] = {0};
    
    if (get_query_param(req, "url", url, sizeof(url)) != ESP_OK || strlen(url) == 0) {
        // Return saved server2 URL from NVS
        nvs_handle_t nvs;
        char saved[256] = {0};
        if (nvs_open("music", NVS_READONLY, &nvs) == ESP_OK) {
            size_t len = sizeof(saved);
            nvs_get_str(nvs, "server_url2", saved, &len);
            nvs_close(nvs);
        }
        char resp[300];
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"url\":\"%s\"}", saved);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, resp);
        return ESP_OK;
    }
    
    url_decode_in_place(url);
    char masked_url2[300];
    int url2_len = strlen(url);
    if (url2_len > 12) {
        snprintf(masked_url2, sizeof(masked_url2), "************%s", url + 12);
    } else {
        strncpy(masked_url2, "***", sizeof(masked_url2) - 1);
        masked_url2[sizeof(masked_url2) - 1] = '\0';
    }
    ESP_LOGI(TAG, "Save music server2 URL: %s", masked_url2);
    
    nvs_handle_t nvs;
    if (nvs_open("music", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "server_url2", url);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t minitv_server_handler(httpd_req_t *req) {
    char url[256] = {0};
    httpd_resp_set_type(req, "application/json");

    if (get_query_param(req, "url", url, sizeof(url)) != ESP_OK || strlen(url) == 0) {
        // GET: return current URL from NVS
        char current[256] = {0};
        nvs_handle_t nvs;
        if (nvs_open("stream", NVS_READONLY, &nvs) == ESP_OK) {
            size_t len = sizeof(current);
            nvs_get_str(nvs, "server_url", current, &len);
            nvs_close(nvs);
        }
        if (strlen(current) == 0) {
            strncpy(current, "http://192.168.0.216:8888", sizeof(current) - 1);
        }
        char resp[300];
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"url\":\"%s\"}", current);
        httpd_resp_sendstr(req, resp);
        return ESP_OK;
    }

    url_decode_in_place(url);
    ESP_LOGI(TAG, "Set MiniTV server URL: %s", url);

    nvs_handle_t nvs;
    if (nvs_open("stream", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "server_url", url);
        nvs_commit(nvs);
        nvs_close(nvs);
    }

    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t music_stream_url_handler(httpd_req_t *req) {
    char url[512] = {0};
    get_query_param(req, "url", url, sizeof(url));
    url_decode_in_place(url);
    
    if (strlen(url) == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing 'url' parameter");
        return ESP_FAIL;
    }
    
    ESP_LOGI(TAG, "Direct stream URL request (length=%d)", (int)strlen(url));
    SdPlayer_Stop();
    int ok = StreamPlayer_PlayDirectUrl(url);
    
    httpd_resp_set_type(req, "application/json");
    if (ok) {
        httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    } else {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"msg\":\"Failed to play URL\"}");
    }
    return ESP_OK;
}

// ====== SD Card Player handlers ======
static esp_err_t sd_list_handler(httpd_req_t *req) {
    char path[256] = "/sdcard";
    get_query_param(req, "path", path, sizeof(path));
    url_decode_in_place(path);
    
    httpd_resp_set_type(req, "application/json");
    
    if (!SdPlayer_IsSdMounted()) {
        httpd_resp_sendstr(req, "{\"mounted\":false,\"files\":[],\"total\":0}");
        return ESP_OK;
    }
    
    // Allocate file entries on heap
    int max_files = 50;
    sd_file_entry_t *entries = (sd_file_entry_t*)malloc(max_files * sizeof(sd_file_entry_t));
    if (!entries) {
        httpd_resp_sendstr(req, "{\"mounted\":true,\"files\":[],\"total\":0}");
        return ESP_OK;
    }
    
    int count = SdPlayer_ListDir(path, entries, max_files);
    int total_playlist = SdPlayer_GetPlaylistSize();
    
    // Build JSON response - chunked to handle large lists
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"mounted\":true,\"total\":%d,\"files\":[", total_playlist);
    httpd_resp_send_chunk(req, buf, strlen(buf));
    
    for (int i = 0; i < count; i++) {
        // Escape any quotes in filenames
        char safe_name[256];
        char safe_path[512];
        int j = 0;
        for (int k = 0; entries[i].name[k] && j < 254; k++) {
            if (entries[i].name[k] == '"' || entries[i].name[k] == '\\') safe_name[j++] = '\\';
            safe_name[j++] = entries[i].name[k];
        }
        safe_name[j] = '\0';
        
        j = 0;
        for (int k = 0; entries[i].path[k] && j < 510; k++) {
            if (entries[i].path[k] == '"' || entries[i].path[k] == '\\') safe_path[j++] = '\\';
            safe_path[j++] = entries[i].path[k];
        }
        safe_path[j] = '\0';
        
        char entry_buf[1024];
        snprintf(entry_buf, sizeof(entry_buf),
            "%s{\"name\":\"%s\",\"path\":\"%s\",\"dir\":%s,\"size\":%ld}",
            i > 0 ? "," : "",
            safe_name, safe_path,
            entries[i].is_dir ? "true" : "false",
            entries[i].size);
        httpd_resp_send_chunk(req, entry_buf, strlen(entry_buf));
    }
    
    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);  // End chunked
    
    free(entries);
    return ESP_OK;
}

static esp_err_t sd_play_handler(httpd_req_t *req) {
    char path[256] = {0};
    get_query_param(req, "path", path, sizeof(path));
    url_decode_in_place(path);
    
    httpd_resp_set_type(req, "application/json");
    if (strlen(path) == 0) {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"msg\":\"Missing path\"}");
        return ESP_OK;
    }
    
    ESP_LOGI(TAG, "SD play: %s", path);
    int ok = SdPlayer_Play(path);
    httpd_resp_sendstr(req, ok ? "{\"status\":\"ok\"}" : "{\"status\":\"error\"}");
    return ESP_OK;
}

static esp_err_t sd_play_all_handler(httpd_req_t *req) {
    char path[256] = "/sdcard";
    get_query_param(req, "path", path, sizeof(path));
    url_decode_in_place(path);
    
    httpd_resp_set_type(req, "application/json");
    ESP_LOGI(TAG, "SD play all from: %s", path);
    
    SdPlayer_ScanAndBuildPlaylist(path);
    SdPlayer_Next();  // Start playing first track
    
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"total\":%d}", SdPlayer_GetPlaylistSize());
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t sd_stop_handler(httpd_req_t *req) {
    SdPlayer_Stop();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t sd_pause_handler(httpd_req_t *req) {
    int state = SdPlayer_GetState();
    if (state == 1) {  // PLAYING
        SdPlayer_Pause();
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"ok\",\"paused\":true}");
    } else if (state == 2) {  // PAUSED
        SdPlayer_Resume();
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"ok\",\"paused\":false}");
    } else {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"ok\",\"paused\":false}");
    }
    return ESP_OK;
}

static esp_err_t sd_next_handler(httpd_req_t *req) {
    SdPlayer_Next();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t sd_prev_handler(httpd_req_t *req) {
    SdPlayer_Previous();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

static esp_err_t sd_status_handler(httpd_req_t *req) {
    int state = SdPlayer_GetState();
    const char* track = SdPlayer_GetCurrentTrack();
    int index = SdPlayer_GetCurrentIndex();
    int total = SdPlayer_GetPlaylistSize();
    
    char resp[512];
    // Escape track name for JSON
    char safe_track[256];
    int j = 0;
    if (track) {
        for (int k = 0; track[k] && j < 254; k++) {
            if (track[k] == '"' || track[k] == '\\') safe_track[j++] = '\\';
            safe_track[j++] = track[k];
        }
    }
    safe_track[j] = '\0';
    
    int repeat_mode = SdPlayer_GetRepeatMode();
    snprintf(resp, sizeof(resp),
        "{\"state\":%d,\"track\":\"%s\",\"index\":%d,\"total\":%d,\"repeat_mode\":%d}",
        state, safe_track, index, total, repeat_mode);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// Handler for repeat mode get/set
static esp_err_t sd_repeat_handler(httpd_req_t *req) {
    char val[8];
    if (get_query_param(req, "mode", val, sizeof(val)) == ESP_OK) {
        int mode = atoi(val);
        ESP_LOGI(TAG, "SD repeat mode set to: %d (%s)", mode,
                 mode == 0 ? "OFF" : mode == 1 ? "REPEAT_ONE" : "REPEAT_ALL");
        SdPlayer_SetRepeatMode(mode);
    }
    
    int current_mode = SdPlayer_GetRepeatMode();
    char resp[48];
    snprintf(resp, sizeof(resp), "{\"mode\":%d}", current_mode);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// Helper: create parent directories recursively (like mkdir -p)
static void mkdir_p(const char *filepath) {
    char tmp[300];
    strncpy(tmp, filepath, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    
    // Find last '/' to get directory path
    char *last_slash = strrchr(tmp, '/');
    if (!last_slash || last_slash == tmp) return;
    *last_slash = '\0';
    
    // Create each directory in the path
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

// SD Upload handler - receives raw file bytes via POST, filename in query param
static esp_err_t sd_upload_handler(httpd_req_t *req) {
    char filepath[300] = {0};
    if (get_query_param(req, "path", filepath, sizeof(filepath)) != ESP_OK) {
        ESP_LOGE(TAG, "SD upload: missing path param");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Missing path param\"}");
        return ESP_OK;
    }
    
    // URL decode the path (JS sends encodeURIComponent which encodes / as %2F)
    url_decode_in_place(filepath);
    ESP_LOGI(TAG, "SD upload: path=%s content_len=%d", filepath, req->content_len);
    
    // Validate path starts with /sdcard
    if (strncmp(filepath, "/sdcard", 7) != 0) {
        ESP_LOGE(TAG, "SD upload: invalid path (not /sdcard): %s", filepath);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Invalid path\",\"detail\":\"Path must start with /sdcard\"}");
        return ESP_OK;
    }
    
    if (!SdPlayer_IsSdMounted()) {
        ESP_LOGE(TAG, "SD upload: SD not mounted");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"SD not mounted\",\"detail\":\"Please insert SD card\"}");
        return ESP_OK;
    }
    
    ESP_LOGI(TAG, "SD upload starting: %s (size=%d)", filepath, req->content_len);
    
    int total_len = req->content_len;
    if (total_len <= 0) {
        ESP_LOGE(TAG, "SD upload: no content (content_len=%d)", total_len);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Empty file\"}");
        return ESP_OK;
    }
    
    // Create parent directories if needed
    mkdir_p(filepath);
    
    // Open file for writing
    FILE *f = fopen(filepath, "wb");
    if (!f) {
        int err = errno;
        ESP_LOGE(TAG, "SD upload: fopen failed for %s (errno=%d: %s)", filepath, err, strerror(err));
        httpd_resp_set_type(req, "application/json");
        char err_buf[256];
        snprintf(err_buf, sizeof(err_buf), "{\"status\":\"error\",\"error\":\"Cannot create file\",\"detail\":\"%s\"}", strerror(err));
        httpd_resp_sendstr(req, err_buf);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "SD upload: file opened successfully for writing");
    
    int received = 0;
    const int CHUNK_SIZE = 8192;  // 8KB buffer for better throughput
    char *buf = (char *)malloc(CHUNK_SIZE);
    if (!buf) {
        fclose(f);
        remove(filepath);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Out of memory\"}");
        return ESP_OK;
    }
    
    bool write_error = false;
    int timeout_count = 0;
    int last_log_received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, buf, CHUNK_SIZE);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                timeout_count++;
                if (timeout_count > 30) {  // Allow more retries for slow connections
                    ESP_LOGE(TAG, "SD upload: too many timeouts at %d/%d bytes", received, total_len);
                    write_error = true;
                    break;
                }
                ESP_LOGW(TAG, "SD upload: timeout #%d, retrying... (%d/%d bytes)", timeout_count, received, total_len);
                continue;
            }
            ESP_LOGE(TAG, "SD upload: recv error %d at %d/%d bytes", ret, received, total_len);
            write_error = true;
            break;
        }
        timeout_count = 0;  // Reset on successful recv
        if (fwrite(buf, 1, ret, f) != (size_t)ret) {
            ESP_LOGE(TAG, "SD upload: fwrite failed at %d/%d bytes", received, total_len);
            write_error = true;
            break;
        }
        received += ret;
        
        // Log progress every 100KB
        if (received - last_log_received >= 102400) {
            ESP_LOGI(TAG, "SD upload progress: %d/%d bytes (%.1f%%)", received, total_len, (received * 100.0 / total_len));
            last_log_received = received;
        }
    }
    
    free(buf);
    fflush(f);
    fclose(f);
    
    if (write_error) {
        remove(filepath);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Write failed\"}");
        return ESP_OK;
    }
    
    ESP_LOGI(TAG, "SD upload OK: %s (%d bytes)", filepath, received);
    
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"size\":%d}", received);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// SD Delete handler
static esp_err_t sd_delete_handler(httpd_req_t *req) {
    char filepath[300] = {0};
    if (get_query_param(req, "path", filepath, sizeof(filepath)) != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Missing path\"}");
        return ESP_OK;
    }
    
    // URL decode the path
    url_decode_in_place(filepath);
    
    ESP_LOGI(TAG, "SD delete request: %s", filepath);
    
    if (strncmp(filepath, "/sdcard", 7) != 0) {
        ESP_LOGE(TAG, "SD delete: invalid path (not /sdcard): %s", filepath);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Invalid path\",\"detail\":\"Path must start with /sdcard\"}");
        return ESP_OK;
    }
    
    if (!SdPlayer_IsSdMounted()) {
        ESP_LOGE(TAG, "SD delete: SD not mounted");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"SD not mounted\",\"detail\":\"Please insert SD card\"}");
        return ESP_OK;
    }
    
    // Check if file exists
    struct stat st;
    if (stat(filepath, &st) != 0) {
        int err = errno;
        ESP_LOGE(TAG, "SD delete: file not found: %s (errno=%d: %s)", filepath, err, strerror(err));
        httpd_resp_set_type(req, "application/json");
        char err_buf[256];
        snprintf(err_buf, sizeof(err_buf), "{\"status\":\"error\",\"error\":\"File not found\",\"detail\":\"%s\"}", strerror(err));
        httpd_resp_sendstr(req, err_buf);
        return ESP_OK;
    }
    
    // Stop playback if deleting currently playing track
    const char* current = SdPlayer_GetCurrentTrack();
    if (current && strcmp(current, filepath) == 0) {
        ESP_LOGI(TAG, "SD delete: stopping playback of current track");
        SdPlayer_Stop();
        vTaskDelay(pdMS_TO_TICKS(100));  // Give time for file to close
    }
    
    // Try to delete
    if (remove(filepath) == 0) {
        ESP_LOGI(TAG, "SD delete OK: %s", filepath);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    } else {
        int err = errno;
        ESP_LOGE(TAG, "SD delete failed: %s (errno=%d: %s)", filepath, err, strerror(err));
        httpd_resp_set_type(req, "application/json");
        char err_buf[256];
        snprintf(err_buf, sizeof(err_buf), "{\"status\":\"error\",\"error\":\"Delete failed\",\"detail\":\"%s\"}", strerror(err));
        httpd_resp_sendstr(req, err_buf);
    }
    return ESP_OK;
}

// ====== Album: Image list handler ======
static esp_err_t img_list_handler(httpd_req_t *req) {
    char path[256] = "/sdcard";
    get_query_param(req, "path", path, sizeof(path));
    url_decode_in_place(path);
    // Strip trailing slash
    int plen = strlen(path);
    if (plen > 1 && path[plen-1] == '/') path[plen-1] = '\0';

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (!SdPlayer_IsSdMounted()) {
        httpd_resp_sendstr(req, "{\"mounted\":false,\"files\":[]}");
        return ESP_OK;
    }

    DIR* dir = opendir(path);
    if (!dir) {
        httpd_resp_sendstr(req, "{\"mounted\":true,\"files\":[]}");
        return ESP_OK;
    }

    httpd_resp_send_chunk(req, "{\"mounted\":true,\"files\":[", -1);
    int count = 0;
    struct dirent* entry;

    // First pass: subdirectories
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
        struct stat st;
        if (stat(full_path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        char safe_name[260], safe_path[516];
        int j = 0;
        for (int k = 0; entry->d_name[k] && j < 258; k++) {
            if (entry->d_name[k] == '"' || entry->d_name[k] == '\\') safe_name[j++] = '\\';
            safe_name[j++] = entry->d_name[k];
        }
        safe_name[j] = '\0';
        j = 0;
        for (int k = 0; full_path[k] && j < 514; k++) {
            if (full_path[k] == '"' || full_path[k] == '\\') safe_path[j++] = '\\';
            safe_path[j++] = full_path[k];
        }
        safe_path[j] = '\0';
        char entry_buf[860];
        snprintf(entry_buf, sizeof(entry_buf),
            "%s{\"name\":\"%s\",\"path\":\"%s\",\"dir\":true,\"img\":false}",
            count > 0 ? "," : "", safe_name, safe_path);
        httpd_resp_send_chunk(req, entry_buf, strlen(entry_buf));
        count++;
    }

    // Second pass: image files only
    rewinddir(dir);
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);
        struct stat st;
        if (stat(full_path, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        const char* ext = strrchr(entry->d_name, '.');
        if (!ext) continue;
        if (strcasecmp(ext, ".jpg") != 0 && strcasecmp(ext, ".jpeg") != 0 &&
            strcasecmp(ext, ".png") != 0 && strcasecmp(ext, ".bmp") != 0 &&
            strcasecmp(ext, ".gif") != 0) continue;
        char safe_name[260], safe_path[516];
        int j = 0;
        for (int k = 0; entry->d_name[k] && j < 258; k++) {
            if (entry->d_name[k] == '"' || entry->d_name[k] == '\\') safe_name[j++] = '\\';
            safe_name[j++] = entry->d_name[k];
        }
        safe_name[j] = '\0';
        j = 0;
        for (int k = 0; full_path[k] && j < 514; k++) {
            if (full_path[k] == '"' || full_path[k] == '\\') safe_path[j++] = '\\';
            safe_path[j++] = full_path[k];
        }
        safe_path[j] = '\0';
        char entry_buf[1024];
        snprintf(entry_buf, sizeof(entry_buf),
            "%s{\"name\":\"%s\",\"path\":\"%s\",\"dir\":false,\"img\":true,\"size\":%ld}",
            count > 0 ? "," : "", safe_name, safe_path, (long)st.st_size);
        httpd_resp_send_chunk(req, entry_buf, strlen(entry_buf));
        count++;
    }

    closedir(dir);
    httpd_resp_send_chunk(req, "]}", -1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// ====== Album: Image serve handler (streams image file from SD card) ======
static esp_err_t img_serve_handler(httpd_req_t *req) {
    char filepath[300] = {0};
    if (get_query_param(req, "path", filepath, sizeof(filepath)) != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "Missing path");
        return ESP_OK;
    }
    url_decode_in_place(filepath);

    // Security: must start with /sdcard
    if (strncmp(filepath, "/sdcard", 7) != 0) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Invalid path");
        return ESP_OK;
    }

    if (!SdPlayer_IsSdMounted()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "SD not mounted");
        return ESP_OK;
    }

    const char* ext = strrchr(filepath, '.');
    const char* content_type = "application/octet-stream";
    if (ext) {
        if (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0)
            content_type = "image/jpeg";
        else if (strcasecmp(ext, ".png") == 0)
            content_type = "image/png";
        else if (strcasecmp(ext, ".bmp") == 0)
            content_type = "image/bmp";
        else if (strcasecmp(ext, ".gif") == 0)
            content_type = "image/gif";
    }

    FILE* f = fopen(filepath, "rb");
    if (!f) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_sendstr(req, "File not found");
        return ESP_OK;
    }

    httpd_resp_set_type(req, content_type);
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    char* buf = (char*)malloc(4096);
    if (!buf) {
        fclose(f);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "OOM");
        return ESP_OK;
    }

    size_t bytes_read;
    esp_err_t send_err = ESP_OK;
    while ((bytes_read = fread(buf, 1, 4096, f)) > 0) {
        send_err = httpd_resp_send_chunk(req, buf, bytes_read);
        if (send_err != ESP_OK) break;
    }
    if (send_err == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    free(buf);
    fclose(f);
    return send_err;
}

// ====== Album display control (slideshow on ESP32 screen) ======
extern void board_album_display_control(const char* action, int index, int interval_ms);
extern int  board_album_is_active(void);
extern int  board_album_get_index(void);
extern int  board_album_get_count(void);

static esp_err_t album_display_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[200] = {0};
    char action_buf[16] = "stop";
    char idx_buf[8] = "-1";
    char interval_buf[10] = "0";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "action",   action_buf,   sizeof(action_buf));
        httpd_query_key_value(query, "index",    idx_buf,      sizeof(idx_buf));
        httpd_query_key_value(query, "interval", interval_buf, sizeof(interval_buf));
    }

    int idx      = atoi(idx_buf);
    int interval = atoi(interval_buf);

    board_album_display_control(action_buf, idx, interval);

    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"active\":%d,\"index\":%d,\"count\":%d}",
             board_album_is_active(), board_album_get_index(), board_album_get_count());
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// ====== Mic Recording handlers ======

static esp_err_t mic_start_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    
    ESP_LOGI(TAG, "MIC_START: handler called");
    
    int sd_mounted = SdPlayer_IsSdMounted();
    ESP_LOGI(TAG, "MIC_START: sd_mounted=%d", sd_mounted);
    if (!sd_mounted) {
        ESP_LOGE(TAG, "MIC_START: FAIL - SD not mounted");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"SD not mounted\"}");
        return ESP_OK;
    }
    
    int already_rec = MicRecorder_IsRecording();
    ESP_LOGI(TAG, "MIC_START: already_recording=%d", already_rec);
    if (already_rec) {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Already recording\"}");
        return ESP_OK;
    }
    
    // Generate filename with timestamp
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
    
    char filepath[128];
    snprintf(filepath, sizeof(filepath), "/sdcard/Recordings/REC_%04d%02d%02d_%02d%02d%02d.wav",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    
    ESP_LOGI(TAG, "MIC_START: calling MicRecorder_Start(%s)", filepath);
    int ok = MicRecorder_Start(filepath);
    ESP_LOGI(TAG, "MIC_START: result=%d", ok);
    if (ok) {
        char resp[256];
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"file\":\"%s\"}", filepath);
        httpd_resp_sendstr(req, resp);
    } else {
        ESP_LOGE(TAG, "MIC_START: FAIL - MicRecorder_Start returned 0");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Failed to start recording\"}");
    }
    return ESP_OK;
}

static esp_err_t mic_stop_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    
    ESP_LOGI(TAG, "MIC_STOP: handler called, isRecording=%d", MicRecorder_IsRecording());
    
    if (!MicRecorder_IsRecording()) {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Not recording\"}");
        return ESP_OK;
    }
    
    int ok = MicRecorder_Stop();
    ESP_LOGI(TAG, "MIC_STOP: result=%d, duration=%lu ms", ok, (unsigned long)MicRecorder_GetDurationMs());
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"%s\"}", ok ? "ok" : "error");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t mic_status_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    
    int recording = MicRecorder_IsRecording();
    uint32_t duration_ms = MicRecorder_GetDurationMs();
    int sd_ok = SdPlayer_IsSdMounted();
    
    ESP_LOGI(TAG, "MIC_STATUS: recording=%d, duration=%lu, sd=%d", recording, (unsigned long)duration_ms, sd_ok);
    
    char resp[192];
    snprintf(resp, sizeof(resp), "{\"recording\":%s,\"duration_ms\":%lu,\"sd_mounted\":%s}",
             recording ? "true" : "false", (unsigned long)duration_ms,
             sd_ok ? "true" : "false");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t rec_list_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    
    if (!SdPlayer_IsSdMounted()) {
        httpd_resp_sendstr(req, "{\"files\":[]}");
        return ESP_OK;
    }
    
    DIR* dir = opendir("/sdcard/Recordings");
    if (!dir) {
        httpd_resp_sendstr(req, "{\"files\":[]}");
        return ESP_OK;
    }
    
    httpd_resp_send_chunk(req, "{\"files\":[", -1);
    
    struct dirent* entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        // Only WAV files
        const char* ext = strrchr(entry->d_name, '.');
        if (!ext || strcasecmp(ext, ".wav") != 0) continue;
        
        char full_path[300];
        snprintf(full_path, sizeof(full_path), "/sdcard/Recordings/%.255s", entry->d_name);
        
        struct stat st;
        if (stat(full_path, &st) != 0) continue;
        
        char buf[640];
        snprintf(buf, sizeof(buf), "%s{\"name\":\"%.255s\",\"path\":\"%.299s\",\"size\":%ld}",
                 count > 0 ? "," : "",
                 entry->d_name, full_path, (long)st.st_size);
        httpd_resp_send_chunk(req, buf, strlen(buf));
        count++;
    }
    closedir(dir);
    
    httpd_resp_send_chunk(req, "]}", -1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t rec_delete_handler(httpd_req_t *req) {
    char filepath[300] = {0};
    if (get_query_param(req, "path", filepath, sizeof(filepath)) != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Missing path\"}");
        return ESP_OK;
    }
    
    url_decode_in_place(filepath);
    httpd_resp_set_type(req, "application/json");
    
    // Validate path is in Recordings directory
    if (strncmp(filepath, "/sdcard/Recordings/", 19) != 0) {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Invalid path\"}");
        return ESP_OK;
    }
    
    // Stop playback if this file is currently playing
    const char* current = SdPlayer_GetCurrentTrack();
    if (current && strcmp(current, filepath) == 0) {
        SdPlayer_Stop();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    
    if (remove(filepath) == 0) {
        httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    } else {
        httpd_resp_sendstr(req, "{\"status\":\"error\",\"error\":\"Delete failed\"}");
    }
    return ESP_OK;
}

// Chat history handler
static esp_err_t chat_history_handler(httpd_req_t *req) {
    const char* history_json = get_chat_history_json();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, history_json);
    return ESP_OK;
}

// Chat send handler
static esp_err_t chat_send_handler(httpd_req_t *req) {
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 2048) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid message length\"}");
        return ESP_OK;
    }
    
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Out of memory\"}");
        return ESP_OK;
    }
    
    int ret = httpd_req_recv(req, buf, total_len);
    if (ret <= 0) {
        free(buf);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Receive failed\"}");
        return ESP_OK;
    }
    buf[ret] = '\0';
    
    // Parse JSON to extract message
    cJSON* root = cJSON_Parse(buf);
    free(buf);
    
    if (!root) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }
    
    cJSON* message = cJSON_GetObjectItem(root, "message");
    if (!cJSON_IsString(message)) {
        cJSON_Delete(root);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Missing message field\"}");
        return ESP_OK;
    }
    
    // Send text to AI
    send_text_to_ai(message->valuestring);
    ESP_LOGI(TAG, "Chat message sent: %s", message->valuestring);
    
    cJSON_Delete(root);
    
    // Response indicating message is being processed
    // Client should poll /chat_history to get AI response
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"status\":\"processing\"}");
    return ESP_OK;
}

// ==================== ALARM & SCHEDULE SYSTEM ====================

#define MAX_ALARMS 10

typedef struct {
    bool used;
    bool enabled;
    char type[12];      // "alarm" or "schedule"
    int hour;
    int minute;
    char repeat[12];    // "once", "daily", "weekday", "weekend"
    char music[256];    // SD card path for alarm
    char music_name[64];
    char message[256];  // Message for schedule
    bool fired_today;   // Prevent re-firing within same minute
} alarm_entry_t;

static alarm_entry_t alarms[MAX_ALARMS];
static SemaphoreHandle_t alarm_mutex = NULL;
static TaskHandle_t alarm_task_handle = NULL;

static void alarm_init(void) {
    if (!alarm_mutex) {
        alarm_mutex = xSemaphoreCreateMutex();
    }
    memset(alarms, 0, sizeof(alarms));
    // Load from NVS
    nvs_handle_t handle;
    if (nvs_open("alarms", NVS_READONLY, &handle) == ESP_OK) {
        for (int i = 0; i < MAX_ALARMS; i++) {
            char key[16];
            size_t len = sizeof(alarm_entry_t);
            snprintf(key, sizeof(key), "alarm_%d", i);
            if (nvs_get_blob(handle, key, &alarms[i], &len) == ESP_OK) {
                ESP_LOGI(TAG, "Loaded alarm %d: %s %02d:%02d %s", i, alarms[i].type, alarms[i].hour, alarms[i].minute, alarms[i].repeat);
            }
        }
        nvs_close(handle);
    }
}

static void alarm_save(void) {
    nvs_handle_t handle;
    if (nvs_open("alarms", NVS_READWRITE, &handle) == ESP_OK) {
        for (int i = 0; i < MAX_ALARMS; i++) {
            char key[16];
            snprintf(key, sizeof(key), "alarm_%d", i);
            if (alarms[i].used) {
                nvs_set_blob(handle, key, &alarms[i], sizeof(alarm_entry_t));
            } else {
                nvs_erase_key(handle, key);
            }
        }
        nvs_commit(handle);
        nvs_close(handle);
    }
}

// Struct to hold pending alarm actions (collected while holding mutex, executed after release)
typedef struct {
    int index;
    char type[16];       // "alarm" or "schedule"
    char music[128];     // SD card path for alarm music (reduced from 256)
    char message[128];   // Message text for schedule (reduced from 256)
} alarm_fire_t;

// Static pending array - avoids putting ~5KB on alarm task stack (saves internal SRAM)
#define MAX_PENDING_ALARMS 3  // Max alarms that can fire at the same minute
static alarm_fire_t s_pending[MAX_PENDING_ALARMS];
static int s_pending_count = 0;

// Public function for MCP tools to add alarms
int alarm_add_from_mcp(const char* type, int hour, int minute, const char* repeat, const char* message, const char* music, const char* music_name) {
    if (!type || !repeat) return -1;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) return -2;
    
    if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return -3;  // Busy
    }
    
    // Find free slot
    int slot = -1;
    for (int i = 0; i < MAX_ALARMS; i++) {
        if (!alarms[i].used) { slot = i; break; }
    }
    
    if (slot < 0) {
        xSemaphoreGive(alarm_mutex);
        return -4;  // Full
    }
    
    memset(&alarms[slot], 0, sizeof(alarm_entry_t));
    alarms[slot].used = true;
    alarms[slot].enabled = true;
    alarms[slot].hour = hour;
    alarms[slot].minute = minute;
    strncpy(alarms[slot].type, type, sizeof(alarms[slot].type) - 1);
    strncpy(alarms[slot].repeat, repeat, sizeof(alarms[slot].repeat) - 1);
    
    if (strcmp(type, "alarm") == 0 && music) {
        strncpy(alarms[slot].music, music, sizeof(alarms[slot].music) - 1);
        if (music_name) strncpy(alarms[slot].music_name, music_name, sizeof(alarms[slot].music_name) - 1);
    } else if (strcmp(type, "schedule") == 0 && message) {
        strncpy(alarms[slot].message, message, sizeof(alarms[slot].message) - 1);
    }
    
    alarm_save();
    xSemaphoreGive(alarm_mutex);
    
    ESP_LOGI(TAG, "MCP alarm added [%d]: %s %02d:%02d %s", slot, type, hour, minute, repeat);
    return slot;  // Success
}

static void alarm_check_task(void *pvParameter) {
    ESP_LOGI(TAG, "⏰ Alarm check task started (stack: 4096 bytes, pending: static)");
    
    // Pending fires - use static array (not on stack) to save internal SRAM
    
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));  // Check every second
        
        time_t now;
        struct tm timeinfo;
        time(&now);
        localtime_r(&now, &timeinfo);
        
        int cur_hour = timeinfo.tm_hour;
        int cur_min = timeinfo.tm_min;
        int cur_sec = timeinfo.tm_sec;
        int cur_wday = timeinfo.tm_wday;  // 0=Sunday, 1=Monday, ..., 6=Saturday
        
        s_pending_count = 0;
        
        // === PHASE 1: Collect alarms to fire (mutex held, fast) ===
        if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        
        for (int i = 0; i < MAX_ALARMS; i++) {
            if (!alarms[i].used || !alarms[i].enabled) continue;
            
            // Check if time matches
            if (alarms[i].hour != cur_hour || alarms[i].minute != cur_min) {
                // Reset fired_today flag when minute changes
                if (alarms[i].fired_today && alarms[i].minute != cur_min) {
                    alarms[i].fired_today = false;
                }
                continue;
            }
            
            // Only trigger at second 0, and only once per minute
            if (cur_sec != 0 || alarms[i].fired_today) continue;
            
            // Check repeat/day matching
            bool should_fire = false;
            if (strcmp(alarms[i].repeat, "once") == 0) {
                should_fire = true;
            } else if (strcmp(alarms[i].repeat, "daily") == 0) {
                should_fire = true;
            } else if (strcmp(alarms[i].repeat, "weekday") == 0) {
                should_fire = (cur_wday >= 1 && cur_wday <= 5);
            } else if (strcmp(alarms[i].repeat, "weekend") == 0) {
                should_fire = (cur_wday == 0 || cur_wday == 6);
            }
            
            if (!should_fire) continue;
            if (s_pending_count >= MAX_PENDING_ALARMS) {
                ESP_LOGW(TAG, "⚠️ Too many alarms at same time, skipping [%d]", i);
                continue;
            }
            
            // Mark as fired and collect for execution outside mutex
            alarms[i].fired_today = true;
            
            s_pending[s_pending_count].index = i;
            strncpy(s_pending[s_pending_count].type, alarms[i].type, sizeof(s_pending[s_pending_count].type) - 1);
            strncpy(s_pending[s_pending_count].music, alarms[i].music, sizeof(s_pending[s_pending_count].music) - 1);
            strncpy(s_pending[s_pending_count].message, alarms[i].message, sizeof(s_pending[s_pending_count].message) - 1);
            s_pending_count++;
            
            // Disable one-time alarms
            if (strcmp(alarms[i].repeat, "once") == 0) {
                alarms[i].enabled = false;
                ESP_LOGI(TAG, "📋 One-time alarm [%d] will be disabled after firing", i);
            }
        }
        
        // Save changes if any alarms fired (fired_today, enabled flags changed)
        if (s_pending_count > 0) {
            alarm_save();
        }
        
        xSemaphoreGive(alarm_mutex);
        
        // === PHASE 2: Execute alarm actions (mutex released, safe for long ops) ===
        for (int p = 0; p < s_pending_count; p++) {
            int idx = s_pending[p].index;
            
            if (strcmp(s_pending[p].type, "alarm") == 0) {
                // 🔔 ALARM MODE: Play music from SD card
                ESP_LOGI(TAG, "🔔 ALARM FIRED [%d] at %02d:%02d → Playing: %s",
                         idx, cur_hour, cur_min, s_pending[p].music);
                SdPlayer_Play(s_pending[p].music);
                
            } else if (strcmp(s_pending[p].type, "schedule") == 0) {
                // 📨 SCHEDULE MODE: Send message to AI server
                ESP_LOGI(TAG, "📨 SCHEDULE FIRED [%d] at %02d:%02d → Message: \"%s\"",
                         idx, cur_hour, cur_min, s_pending[p].message);
                send_text_to_ai(s_pending[p].message);
                ESP_LOGI(TAG, "📨 Message [%d] sent, server will respond via TTS", idx);
            }
        }
        
        // Save periodically (every 60 seconds) to persist fired_today changes
        if (cur_sec == 30) {
            if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                alarm_save();
                xSemaphoreGive(alarm_mutex);
            }
        }
    }
}

static void alarm_start_task(void) {
    if (alarm_task_handle == NULL) {
        alarm_init();
        xTaskCreatePinnedToCore(alarm_check_task, "alarm_task", 4096, NULL, 3, &alarm_task_handle, 0);
    }
}

// ======== RADIO HANDLERS ========

// Handler: POST /radio_play?station=X
static esp_err_t radio_play_handler(httpd_req_t *req) {
    int station = get_query_param_int(req, "station", -1);
    
    if (station < 0 || station >= 10) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid station (0-9)\"}");
        return ESP_OK;
    }
    
    RadioPlayer_PlayStation(station);
    ESP_LOGI(TAG, "📻 Radio: Play station %d", station);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: POST /radio_stop
static esp_err_t radio_stop_handler(httpd_req_t *req) {
    RadioPlayer_Stop();
    ESP_LOGI(TAG, "📻 Radio: Stopped");
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: POST /radio_next
static esp_err_t radio_next_handler(httpd_req_t *req) {
    RadioPlayer_Next();
    ESP_LOGI(TAG, "📻 Radio: Next station");
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: POST /radio_prev
static esp_err_t radio_prev_handler(httpd_req_t *req) {
    RadioPlayer_Previous();
    ESP_LOGI(TAG, "📻 Radio: Previous station");
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: POST /radio_volume?gain=X
static esp_err_t radio_volume_handler(httpd_req_t *req) {
    char gain_str[16];
    if (get_query_param(req, "gain", gain_str, sizeof(gain_str)) != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Missing gain param\"}");
        return ESP_OK;
    }
    
    float gain = atof(gain_str);
    if (gain < 0.5f || gain > 8.0f) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Gain must be 0.5-8.0\"}");
        return ESP_OK;
    }
    
    RadioPlayer_SetVolumeGain(gain);
    ESP_LOGI(TAG, "📻 Radio: Volume gain set to %.1fx", gain);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: GET /radio_status
// Handler: GET /radio_status
static esp_err_t radio_status_handler(httpd_req_t *req) {
    int state = RadioPlayer_GetState();
    int station = RadioPlayer_GetCurrentStation();
    float gain = RadioPlayer_GetVolumeGain();
    
    const char* stations[] = {
        "VOV1 - Kênh Tiếng Nói Việt Nam",
        "VOV2 - Kênh Tin Tức",
        "VOV3 - Kênh Thông Tin - Giải Trí",
        "VOV4 - Kênh Đối Ngoại",
        "VOV5 - Kênh Dân Tộc",
        "VOV6 - Kênh Bình Dương",
        "VOV Giao Thông Thành Phố Hồ Chí Minh",
        "VOV Giao Thông Hà Nội",
        "VOV Mekong",
        "VOV 24/7"
    };
    
    const char* state_str = "stopped";
    if (state == RADIO_PLAYING) state_str = "playing";
    else if (state == RADIO_CONNECTING) state_str = "connecting";
    else if (state == RADIO_BUFFERING) state_str = "buffering";
    else if (state == RADIO_ERROR) state_str = "error";
    
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", state_str);
    cJSON_AddNumberToObject(root, "station", station);
    cJSON_AddStringToObject(root, "station_name", station >= 0 && station < 10 ? stations[station] : "Unknown");
    cJSON_AddNumberToObject(root, "volume_gain", gain);
    
    cJSON *stations_arr = cJSON_CreateArray();
    for (int i = 0; i < 10; i++) {
        cJSON *st = cJSON_CreateObject();
        cJSON_AddNumberToObject(st, "id", i);
        cJSON_AddStringToObject(st, "name", stations[i]);
        cJSON_AddItemToArray(stations_arr, st);
    }
    cJSON_AddItemToObject(root, "stations", stations_arr);
    
    char *json_str = cJSON_Print(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// Handler: POST /alarm_add
static esp_err_t alarm_add_handler(httpd_req_t *req) {
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 1024) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid request\"}");
        return ESP_OK;
    }
    
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Out of memory\"}");
        return ESP_OK;
    }
    
    int ret = httpd_req_recv(req, buf, total_len);
    if (ret <= 0) {
        free(buf);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Receive failed\"}");
        return ESP_OK;
    }
    buf[ret] = '\0';
    
    cJSON* root = cJSON_Parse(buf);
    free(buf);
    
    if (!root) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid JSON\"}");
        return ESP_OK;
    }
    
    cJSON* type_j = cJSON_GetObjectItem(root, "type");
    cJSON* time_j = cJSON_GetObjectItem(root, "time");
    cJSON* repeat_j = cJSON_GetObjectItem(root, "repeat");
    
    if (!cJSON_IsString(type_j) || !cJSON_IsString(time_j) || !cJSON_IsString(repeat_j)) {
        cJSON_Delete(root);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Missing fields\"}");
        return ESP_OK;
    }
    
    // Parse time "HH:MM"
    int hour = 0, minute = 0;
    if (sscanf(time_j->valuestring, "%d:%d", &hour, &minute) != 2) {
        cJSON_Delete(root);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid time format\"}");
        return ESP_OK;
    }
    
    if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        cJSON_Delete(root);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Busy\"}");
        return ESP_OK;
    }
    
    // Find free slot
    int slot = -1;
    for (int i = 0; i < MAX_ALARMS; i++) {
        if (!alarms[i].used) { slot = i; break; }
    }
    
    if (slot < 0) {
        xSemaphoreGive(alarm_mutex);
        cJSON_Delete(root);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Đã đầy (tối đa 10)\"}");
        return ESP_OK;
    }
    
    memset(&alarms[slot], 0, sizeof(alarm_entry_t));
    alarms[slot].used = true;
    alarms[slot].enabled = true;
    alarms[slot].hour = hour;
    alarms[slot].minute = minute;
    strncpy(alarms[slot].type, type_j->valuestring, sizeof(alarms[slot].type) - 1);
    strncpy(alarms[slot].repeat, repeat_j->valuestring, sizeof(alarms[slot].repeat) - 1);
    
    if (strcmp(type_j->valuestring, "alarm") == 0) {
        cJSON* music_j = cJSON_GetObjectItem(root, "music");
        cJSON* music_name_j = cJSON_GetObjectItem(root, "music_name");
        if (cJSON_IsString(music_j)) strncpy(alarms[slot].music, music_j->valuestring, sizeof(alarms[slot].music) - 1);
        if (cJSON_IsString(music_name_j)) strncpy(alarms[slot].music_name, music_name_j->valuestring, sizeof(alarms[slot].music_name) - 1);
    } else if (strcmp(type_j->valuestring, "schedule") == 0) {
        cJSON* msg_j = cJSON_GetObjectItem(root, "message");
        if (cJSON_IsString(msg_j)) strncpy(alarms[slot].message, msg_j->valuestring, sizeof(alarms[slot].message) - 1);
    }
    
    alarm_save();
    xSemaphoreGive(alarm_mutex);
    
    ESP_LOGI(TAG, "Alarm added [%d]: %s %02d:%02d %s", slot, alarms[slot].type, hour, minute, alarms[slot].repeat);
    
    cJSON_Delete(root);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: GET /alarm_list
static esp_err_t alarm_list_handler(httpd_req_t *req) {
    if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"alarms\":[]}");
        return ESP_OK;
    }
    
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_AddArrayToObject(root, "alarms");
    
    for (int i = 0; i < MAX_ALARMS; i++) {
        if (!alarms[i].used) continue;
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "type", alarms[i].type);
        char time_str[8];
        snprintf(time_str, sizeof(time_str), "%02d:%02d", alarms[i].hour, alarms[i].minute);
        cJSON_AddStringToObject(item, "time", time_str);
        cJSON_AddStringToObject(item, "repeat", alarms[i].repeat);
        cJSON_AddBoolToObject(item, "enabled", alarms[i].enabled);
        if (strcmp(alarms[i].type, "alarm") == 0) {
            cJSON_AddStringToObject(item, "music", alarms[i].music);
            cJSON_AddStringToObject(item, "music_name", alarms[i].music_name);
        } else {
            cJSON_AddStringToObject(item, "message", alarms[i].message);
        }
        cJSON_AddItemToArray(arr, item);
    }
    
    xSemaphoreGive(alarm_mutex);
    
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json ? json : "{\"alarms\":[]}");
    if (json) free(json);
    return ESP_OK;
}

// Handler: GET /alarm_toggle?idx=N&enabled=0|1
static esp_err_t alarm_toggle_handler(httpd_req_t *req) {
    char val[8] = {0};
    int idx = -1;
    int en = -1;
    
    if (get_query_param(req, "idx", val, sizeof(val)) == ESP_OK) idx = atoi(val);
    if (get_query_param(req, "enabled", val, sizeof(val)) == ESP_OK) en = atoi(val);
    
    if (idx < 0 || idx >= MAX_ALARMS) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid index\"}");
        return ESP_OK;
    }
    
    if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        // Find the idx-th used alarm
        int count = 0;
        for (int i = 0; i < MAX_ALARMS; i++) {
            if (!alarms[i].used) continue;
            if (count == idx) {
                alarms[i].enabled = (en == 1);
                alarms[i].fired_today = false;
                ESP_LOGI(TAG, "Alarm [%d] %s", i, en ? "enabled" : "disabled");
                break;
            }
            count++;
        }
        alarm_save();
        xSemaphoreGive(alarm_mutex);
    }
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Handler: GET /alarm_delete?idx=N
static esp_err_t alarm_delete_handler(httpd_req_t *req) {
    char val[8] = {0};
    int idx = -1;
    
    if (get_query_param(req, "idx", val, sizeof(val)) == ESP_OK) idx = atoi(val);
    
    if (idx < 0 || idx >= MAX_ALARMS) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"Invalid index\"}");
        return ESP_OK;
    }
    
    if (xSemaphoreTake(alarm_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        int count = 0;
        for (int i = 0; i < MAX_ALARMS; i++) {
            if (!alarms[i].used) continue;
            if (count == idx) {
                memset(&alarms[i], 0, sizeof(alarm_entry_t));
                ESP_LOGI(TAG, "Alarm [%d] deleted", i);
                break;
            }
            count++;
        }
        alarm_save();
        xSemaphoreGive(alarm_mutex);
    }
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// URI handlers
static const httpd_uri_t uri_sleep_config = {
    .uri = "/sleep_config",
    .method = HTTP_GET,
    .handler = sleep_config_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_get_sleep_config = {
    .uri = "/get_sleep_config",
    .method = HTTP_GET,
    .handler = get_sleep_config_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_powersave = {
    .uri = "/music_powersave",
    .method = HTTP_GET,
    .handler = music_powersave_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_root = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = root_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_search = {
    .uri = "/music_search",
    .method = HTTP_GET,
    .handler = music_search_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_stop = {
    .uri = "/music_stop",
    .method = HTTP_GET,
    .handler = music_stop_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_status = {
    .uri = "/music_status",
    .method = HTTP_GET,
    .handler = music_status_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_server = {
    .uri = "/music_server",
    .method = HTTP_GET,
    .handler = music_server_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_minitv_server = {
    .uri = "/minitv_server",
    .method = HTTP_GET,
    .handler = minitv_server_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_stream_url = {
    .uri = "/music_stream_url",
    .method = HTTP_GET,
    .handler = music_stream_url_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_music_server2 = {
    .uri = "/music_server2",
    .method = HTTP_GET,
    .handler = music_server2_handler,
    .user_ctx = NULL
};

// SD Card player URI handlers
static const httpd_uri_t uri_sd_list = {
    .uri = "/sd_list",
    .method = HTTP_GET,
    .handler = sd_list_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_play = {
    .uri = "/sd_play",
    .method = HTTP_GET,
    .handler = sd_play_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_play_all = {
    .uri = "/sd_play_all",
    .method = HTTP_GET,
    .handler = sd_play_all_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_stop = {
    .uri = "/sd_stop",
    .method = HTTP_GET,
    .handler = sd_stop_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_pause = {
    .uri = "/sd_pause",
    .method = HTTP_GET,
    .handler = sd_pause_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_next = {
    .uri = "/sd_next",
    .method = HTTP_GET,
    .handler = sd_next_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_prev = {
    .uri = "/sd_prev",
    .method = HTTP_GET,
    .handler = sd_prev_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_status = {
    .uri = "/sd_status",
    .method = HTTP_GET,
    .handler = sd_status_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_repeat = {
    .uri = "/sd_repeat",
    .method = HTTP_GET,
    .handler = sd_repeat_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_upload = {
    .uri = "/sd_upload",
    .method = HTTP_POST,
    .handler = sd_upload_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_sd_delete = {
    .uri = "/sd_delete",
    .method = HTTP_GET,
    .handler = sd_delete_handler,
    .user_ctx = NULL
};

// Mic Recorder URI handlers
static const httpd_uri_t uri_mic_start = {
    .uri = "/mic_start",
    .method = HTTP_GET,
    .handler = mic_start_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_mic_stop = {
    .uri = "/mic_stop",
    .method = HTTP_GET,
    .handler = mic_stop_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_mic_status = {
    .uri = "/mic_status",
    .method = HTTP_GET,
    .handler = mic_status_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_rec_list = {
    .uri = "/rec_list",
    .method = HTTP_GET,
    .handler = rec_list_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_rec_delete = {
    .uri = "/rec_delete",
    .method = HTTP_GET,
    .handler = rec_delete_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_chat_send = {
    .uri = "/chat_send",
    .method = HTTP_POST,
    .handler = chat_send_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_chat_history = {
    .uri = "/chat_history",
    .method = HTTP_GET,
    .handler = chat_history_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_radio_play = {
    .uri = "/radio_play",
    .method = HTTP_POST,
    .handler = radio_play_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_radio_stop = {
    .uri = "/radio_stop",
    .method = HTTP_POST,
    .handler = radio_stop_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_radio_next = {
    .uri = "/radio_next",
    .method = HTTP_POST,
    .handler = radio_next_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_radio_prev = {
    .uri = "/radio_prev",
    .method = HTTP_POST,
    .handler = radio_prev_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_radio_volume = {
    .uri = "/radio_volume",
    .method = HTTP_POST,
    .handler = radio_volume_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_radio_status = {
    .uri = "/radio_status",
    .method = HTTP_GET,
    .handler = radio_status_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_alarm_add = {
    .uri = "/alarm_add",
    .method = HTTP_POST,
    .handler = alarm_add_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_alarm_list = {
    .uri = "/alarm_list",
    .method = HTTP_GET,
    .handler = alarm_list_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_alarm_toggle = {
    .uri = "/alarm_toggle",
    .method = HTTP_GET,
    .handler = alarm_toggle_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_alarm_delete = {
    .uri = "/alarm_delete",
    .method = HTTP_GET,
    .handler = alarm_delete_handler,
    .user_ctx = NULL
};

// Album URI handlers
static const httpd_uri_t uri_img_list = {
    .uri = "/img_list",
    .method = HTTP_GET,
    .handler = img_list_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_img_serve = {
    .uri = "/img_serve",
    .method = HTTP_GET,
    .handler = img_serve_handler,
    .user_ctx = NULL
};

static const httpd_uri_t uri_album_display = {
    .uri = "/album/display",
    .method = HTTP_GET,
    .handler = album_display_handler,
    .user_ctx = NULL
};

httpd_handle_t webserver_start(void) {
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.task_priority = tskIDLE_PRIORITY + 3;  // Below AFE (prio 5) to prevent fetch starvation
    config.lru_purge_enable = true;
    config.max_uri_handlers = 100;  // Increased for all endpoints + radio + IR + alarm + mic recorder + friend handlers + album + album_display + telegram
    config.max_resp_headers = 8;
    config.recv_wait_timeout = 120;  // 120s timeout for large file uploads (slow connections)
    config.send_wait_timeout = 60;  // 60s send timeout for large responses
    config.stack_size = 16384;  // 16KB stack for upload handler with mkdir
    config.uri_match_fn = httpd_uri_match_wildcard;  // Support wildcards in URI
    config.max_uri_len = 1024;  // Allow longer URIs for file paths with URL encoding
    
    ESP_LOGI(TAG, "Starting web server on port %d", config.server_port);
    
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &uri_root);
        httpd_register_uri_handler(server, &uri_sleep_config);
        httpd_register_uri_handler(server, &uri_get_sleep_config);
        httpd_register_uri_handler(server, &uri_music_powersave);
        httpd_register_uri_handler(server, &uri_music_search);
        httpd_register_uri_handler(server, &uri_music_stop);
        httpd_register_uri_handler(server, &uri_music_status);
        httpd_register_uri_handler(server, &uri_music_server);
        httpd_register_uri_handler(server, &uri_minitv_server);
        httpd_register_uri_handler(server, &uri_music_stream_url);
        httpd_register_uri_handler(server, &uri_music_server2);
        // SD Card handlers
        httpd_register_uri_handler(server, &uri_sd_list);
        httpd_register_uri_handler(server, &uri_sd_play);
        httpd_register_uri_handler(server, &uri_sd_play_all);
        httpd_register_uri_handler(server, &uri_sd_stop);
        httpd_register_uri_handler(server, &uri_sd_pause);
        httpd_register_uri_handler(server, &uri_sd_next);
        httpd_register_uri_handler(server, &uri_sd_prev);
        httpd_register_uri_handler(server, &uri_sd_status);
        httpd_register_uri_handler(server, &uri_sd_repeat);
        httpd_register_uri_handler(server, &uri_sd_upload);
        httpd_register_uri_handler(server, &uri_sd_delete);
        // Mic Recorder handlers
        httpd_register_uri_handler(server, &uri_mic_start);
        httpd_register_uri_handler(server, &uri_mic_stop);
        httpd_register_uri_handler(server, &uri_mic_status);
        httpd_register_uri_handler(server, &uri_rec_list);
        httpd_register_uri_handler(server, &uri_rec_delete);
        // Chat AI handlers
        httpd_register_uri_handler(server, &uri_chat_send);
        httpd_register_uri_handler(server, &uri_chat_history);
        // Radio handlers
        httpd_register_uri_handler(server, &uri_radio_play);
        httpd_register_uri_handler(server, &uri_radio_stop);
        httpd_register_uri_handler(server, &uri_radio_next);
        httpd_register_uri_handler(server, &uri_radio_prev);
        httpd_register_uri_handler(server, &uri_radio_volume);
        httpd_register_uri_handler(server, &uri_radio_status);
        // Alarm & Schedule handlers
        httpd_register_uri_handler(server, &uri_alarm_add);
        httpd_register_uri_handler(server, &uri_alarm_list);
        httpd_register_uri_handler(server, &uri_alarm_toggle);
        httpd_register_uri_handler(server, &uri_alarm_delete);
        // Album handlers
        httpd_register_uri_handler(server, &uri_img_list);
        httpd_register_uri_handler(server, &uri_img_serve);
        httpd_register_uri_handler(server, &uri_album_display);
        
        // Start alarm check task
        alarm_start_task();
        
        ESP_LOGI(TAG, "Web server started!");
        return server;
    }
    
    ESP_LOGE(TAG, "Failed to start web server!");
    return NULL;
}

void webserver_stop(httpd_handle_t server) {
    if (server) {
        httpd_stop(server);
    }
}
