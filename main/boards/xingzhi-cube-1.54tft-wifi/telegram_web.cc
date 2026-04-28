#include "telegram_web.h"
#include "telegram_sender.h"

#include <esp_http_server.h>
#include <esp_log.h>
#include <cJSON.h>
#include <string.h>

static const char* TAG = "TelegramWeb";

// ─── GET /telegram ─────────────────────────────────────────────────────────

static esp_err_t HandleTelegramPage(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, TELEGRAM_PAGE_HTML, strlen(TELEGRAM_PAGE_HTML));
}

// ─── GET /api/telegram/config ──────────────────────────────────────────────

static esp_err_t HandleTelegramConfigGet(httpd_req_t* req)
{
    std::string chat_id = TelegramGetChatId();
    std::string token   = TelegramGetToken();

    // Mask most of the token for security — show first 10 chars only
    std::string masked_token = token;
    if (masked_token.size() > 10) {
        masked_token = masked_token.substr(0, 10) + "***";
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "chat_id", chat_id.c_str());
    cJSON_AddStringToObject(root, "token",   masked_token.c_str());
    char* json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_send(req, json_str, strlen(json_str));
    cJSON_free(json_str);
    return ret;
}

// ─── POST /api/telegram/config ─────────────────────────────────────────────

static esp_err_t HandleTelegramConfigPost(httpd_req_t* req)
{
    char buf[512];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    buf[len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON* j_token   = cJSON_GetObjectItem(root, "token");
    cJSON* j_chat_id = cJSON_GetObjectItem(root, "chat_id");

    bool saved = false;
    if (cJSON_IsString(j_token) && j_token->valuestring[0] != '\0' &&
        // Don't overwrite if frontend sent the masked value back
        strstr(j_token->valuestring, "***") == nullptr) {
        TelegramSetToken(j_token->valuestring);
        saved = true;
    }
    if (cJSON_IsString(j_chat_id) && j_chat_id->valuestring[0] != '\0') {
        TelegramSetChatId(j_chat_id->valuestring);
        saved = true;
    }
    cJSON_Delete(root);

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp,   "ok",      saved);
    cJSON_AddStringToObject(resp, "message", saved ? "Đã lưu cấu hình Telegram ✓"
                                                   : "Không có thay đổi nào");
    char* resp_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_send(req, resp_str, strlen(resp_str));
    cJSON_free(resp_str);
    return ret;
}

// ─── POST /api/telegram/test ───────────────────────────────────────────────
// Saves config then sends a test message — all in one step for convenience.

static esp_err_t HandleTelegramTest(httpd_req_t* req)
{
    char buf[512];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    buf[len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON* j_token   = cJSON_GetObjectItem(root, "token");
    cJSON* j_chat_id = cJSON_GetObjectItem(root, "chat_id");

    // Temporarily apply values from the form (don't save yet — that's save's job)
    if (cJSON_IsString(j_token) && strstr(j_token->valuestring, "***") == nullptr) {
        TelegramSetToken(j_token->valuestring);
    }
    if (cJSON_IsString(j_chat_id)) {
        TelegramSetChatId(j_chat_id->valuestring);
    }
    cJSON_Delete(root);

    std::string result = TelegramSend("🤖 ESP32 test: Telegram đã được cấu hình thành công!");
    bool ok = (result.find("thành công") != std::string::npos);

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp,   "ok",      ok);
    cJSON_AddStringToObject(resp, "message", result.c_str());
    char* resp_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_send(req, resp_str, strlen(resp_str));
    cJSON_free(resp_str);
    return ret;
}

// ─── Register all routes ──────────────────────────────────────────────────

void RegisterTelegramRoutes(httpd_handle_t server)
{
    httpd_uri_t page_uri = {
        .uri     = "/telegram",
        .method  = HTTP_GET,
        .handler = HandleTelegramPage,
        .user_ctx= nullptr
    };
    httpd_register_uri_handler(server, &page_uri);

    httpd_uri_t cfg_get_uri = {
        .uri     = "/api/telegram/config",
        .method  = HTTP_GET,
        .handler = HandleTelegramConfigGet,
        .user_ctx= nullptr
    };
    httpd_register_uri_handler(server, &cfg_get_uri);

    httpd_uri_t cfg_post_uri = {
        .uri     = "/api/telegram/config",
        .method  = HTTP_POST,
        .handler = HandleTelegramConfigPost,
        .user_ctx= nullptr
    };
    httpd_register_uri_handler(server, &cfg_post_uri);

    httpd_uri_t test_uri = {
        .uri     = "/api/telegram/test",
        .method  = HTTP_POST,
        .handler = HandleTelegramTest,
        .user_ctx= nullptr
    };
    httpd_register_uri_handler(server, &test_uri);

    ESP_LOGI(TAG, "===== Telegram config page: http://<IP>/telegram =====");
}
