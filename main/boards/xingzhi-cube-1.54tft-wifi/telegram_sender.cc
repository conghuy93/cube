#include "telegram_sender.h"
#include "application.h"

#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <cJSON.h>
#include <string>

static const char* TAG = "Telegram";

// ─── JSON string escaping ─────────────────────────────────────────────────────

static std::string json_escape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    // Control character — encode as \uXXXX
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
                break;
        }
    }
    return out;
}

// ─── Public API ───────────────────────────────────────────────────────────────

std::string TelegramSend(const std::string& message)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("telegram", NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        return "Không thể mở NVS: " + std::string(esp_err_to_name(err));
    }

    std::string token, chat_id;
    size_t len = 0;
    
    // Read token
    if (nvs_get_str(nvs, "token", nullptr, &len) == ESP_OK && len > 0) {
        token.resize(len);
        nvs_get_str(nvs, "token", token.data(), &len);
        while (!token.empty() && token.back() == '\0') token.pop_back();
    }
    
    // Read chat_id
    len = 0;
    if (nvs_get_str(nvs, "chat_id", nullptr, &len) == ESP_OK && len > 0) {
        chat_id.resize(len);
        nvs_get_str(nvs, "chat_id", chat_id.data(), &len);
        while (!chat_id.empty() && chat_id.back() == '\0') chat_id.pop_back();
    }
    
    nvs_close(nvs);

    if (token.empty() || chat_id.empty()) {
        return "Chua cau hinh Telegram. Vao http://<IP>/telegram de nhap token va chat_id.";
    }

    // Build URL and POST body
    std::string url  = "https://api.telegram.org/bot" + token + "/sendMessage";
    std::string body = "{\"chat_id\":\"" + json_escape(chat_id)  + "\","
                        "\"text\":\""    + json_escape(message)  + "\"}";

    esp_http_client_config_t cfg = {};
    cfg.url                      = url.c_str();
    cfg.timeout_ms               = 10000;
    cfg.crt_bundle_attach        = esp_crt_bundle_attach;  // use built-in Mozilla CA bundle
    cfg.disable_auto_redirect    = false;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return "Không khởi tạo được HTTP client";
    }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body.c_str(), (int)body.size());

    esp_err_t http_err = esp_http_client_perform(client);
    int       status   = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (http_err == ESP_OK && status == 200) {
        ESP_LOGI(TAG, "Message sent OK (chat_id=%s)", chat_id.c_str());
        return "Đã gửi tin nhắn Telegram thành công ✓";
    }

    ESP_LOGE(TAG, "Send failed: esp_err=%d  HTTP %d", http_err, status);
    if (http_err != ESP_OK) {
        return std::string("Lỗi mạng khi gửi Telegram: ") + esp_err_to_name(http_err);
    }
    return "Telegram API trả về HTTP " + std::to_string(status) +
           " — kiểm tra lại token hoặc chat_id.";
}

void TelegramSetChatId(const std::string& chat_id)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("telegram", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        nvs_set_str(nvs, "chat_id", chat_id.c_str());
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "chat_id saved: %s", chat_id.c_str());
        vTaskDelay(pdMS_TO_TICKS(100));
    } else {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
    }
}

std::string TelegramGetChatId()
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("telegram", NVS_READONLY, &nvs);
    if (err != ESP_OK) return "";
    
    size_t len = 0;
    if (nvs_get_str(nvs, "chat_id", nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return "";
    }
    
    std::string value;
    value.resize(len);
    nvs_get_str(nvs, "chat_id", value.data(), &len);
    while (!value.empty() && value.back() == '\0') value.pop_back();
    nvs_close(nvs);
    return value;
}

void TelegramSetToken(const std::string& token)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("telegram", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        nvs_set_str(nvs, "token", token.c_str());
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "bot token updated");
        vTaskDelay(pdMS_TO_TICKS(100));
    } else {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
    }
}

std::string TelegramGetToken()
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("telegram", NVS_READONLY, &nvs);
    if (err != ESP_OK) return "";
    
    size_t len = 0;
    if (nvs_get_str(nvs, "token", nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(nvs);
        return "";
    }
    
    std::string value;
    value.resize(len);
    nvs_get_str(nvs, "token", value.data(), &len);
    while (!value.empty() && value.back() == '\0') value.pop_back();
    nvs_close(nvs);
    return value;
}

// ─── Telegram → AI polling ────────────────────────────────────────────────────

// Last processed update_id — kept in RAM (resets on reboot, which is fine).
static int64_t s_last_update_id = -1;
static bool    s_polling_started = false;

static void telegram_poll_task(void* /*arg*/)
{
    ESP_LOGI(TAG, "Poll task started");
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(5000));  // poll every 5 s

        std::string token   = TelegramGetToken();
        std::string chat_id = TelegramGetChatId();
        if (token.empty()) continue;  // not configured yet

        // Build getUpdates URL
        std::string url = "https://api.telegram.org/bot" + token +
                          "/getUpdates?limit=5&timeout=0";
        if (s_last_update_id >= 0) {
            url += "&offset=" + std::to_string(s_last_update_id + 1);
        }

        esp_http_client_config_t cfg = {};
        cfg.url              = url.c_str();
        cfg.timeout_ms       = 10000;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;

        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) continue;

        if (esp_http_client_open(client, 0) != ESP_OK) {
            esp_http_client_cleanup(client);
            continue;
        }

        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);

        // Read response body (max 8 KB)
        std::string body;
        if (status == 200) {
            char chunk[256];
            int rd;
            while ((rd = esp_http_client_read(client, chunk, sizeof(chunk))) > 0 &&
                   body.size() < 8192) {
                body.append(chunk, rd);
            }
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (body.empty() || status != 200) continue;

        // Parse JSON response
        cJSON* root = cJSON_Parse(body.c_str());
        if (!root) continue;

        cJSON* ok_field = cJSON_GetObjectItem(root, "ok");
        cJSON* result   = cJSON_GetObjectItem(root, "result");

        if (cJSON_IsTrue(ok_field) && cJSON_IsArray(result)) {
            int n = cJSON_GetArraySize(result);
            for (int i = 0; i < n; i++) {
                cJSON* update = cJSON_GetArrayItem(result, i);

                // Advance offset so this update is not fetched again
                cJSON* uid_j = cJSON_GetObjectItem(update, "update_id");
                if (cJSON_IsNumber(uid_j)) {
                    int64_t uid = (int64_t)uid_j->valuedouble;
                    if (uid > s_last_update_id) s_last_update_id = uid;
                }

                // Only handle regular messages
                cJSON* msg = cJSON_GetObjectItem(update, "message");
                if (!msg) continue;

                // Security: only accept messages from the configured chat_id
                if (!chat_id.empty()) {
                    cJSON* chat = cJSON_GetObjectItem(msg, "chat");
                    cJSON* id_j = cJSON_GetObjectItem(chat, "id");
                    if (!cJSON_IsNumber(id_j)) continue;
                    char id_str[24];
                    snprintf(id_str, sizeof(id_str), "%.0f", id_j->valuedouble);
                    if (chat_id != id_str) {
                        ESP_LOGW(TAG, "Poll: skip msg from unauthorized chat_id %s", id_str);
                        continue;
                    }
                }

                // Forward text to AI
                cJSON* text_j = cJSON_GetObjectItem(msg, "text");
                if (!cJSON_IsString(text_j) || !text_j->valuestring[0]) continue;

                std::string text(text_j->valuestring);
                ESP_LOGI(TAG, "Poll: Telegram→AI: \"%s\"", text.c_str());
                Application::GetInstance().SendChatText(text);
            }
        }

        cJSON_Delete(root);
    }
}

void TelegramStartPolling()
{
    if (s_polling_started) return;
    s_polling_started = true;
    xTaskCreate(telegram_poll_task, "tg_poll", 6144, nullptr, 3, nullptr);
    ESP_LOGI(TAG, "Telegram→AI polling started (every 5 s)");
}
