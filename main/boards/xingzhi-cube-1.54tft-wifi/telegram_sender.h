#pragma once
#include <string>

/**
 * Send a message to the owner's Telegram chat.
 *
 * Bot token and chat_id are read from NVS namespace "telegram":
 *   - key "token"   : bot token  (set via web UI at http://<IP>/telegram)
 *   - key "chat_id" : recipient  (set via web UI at http://<IP>/telegram)
 *
 * Returns a human-readable result string (Vietnamese).
 */
std::string TelegramSend(const std::string& message);

/** Persist the owner's chat_id to NVS so TelegramSend can use it. */
void TelegramSetChatId(const std::string& chat_id);

/** Return the currently stored chat_id (empty string if not set). */
std::string TelegramGetChatId();

/** Optionally update the bot token stored in NVS. */
void TelegramSetToken(const std::string& token);

/** Return the currently stored bot token (empty if not yet configured). */
std::string TelegramGetToken();

/**
 * Start a background FreeRTOS task that polls Telegram getUpdates every 5 s
 * and forwards any incoming text message (from the configured chat_id) to the
 * AI chat via Application::SendChatText().
 * Safe to call once after WiFi is connected.  Calling it a second time is a
 * no-op.
 */
void TelegramStartPolling();
