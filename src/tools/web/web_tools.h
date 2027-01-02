#pragma once

#include <Arduino.h>
#include <cJSON.h>

/**
 * @brief Initialize the Web Search & Webpage Reader tool suite (`web_search`, `fetch_webpage`).
 *        Uses Gemini REST `:generateContent` with server-side `google_search` and `url_context`
 *        (plus direct HTTP HTML-to-text fallback), keeping the Gemini Live native-audio
 *        WebSocket free of `1007 CONTENT_TYPE_AUDIO` tool-mixing errors.
 *
 * @param api_key        Google Gemini API key.
 * @param preferred_model Optional model from setup.txt (e.g. GEMINI_DEV_MODEL); falls back to "gemini-flash-latest".
 * @return true if api_key is present and suite was registered.
 */
bool web_tools_init(const String& api_key, const String& preferred_model = "");

/**
 * @brief Return true if web tools are configured (valid GEMINI_API_KEY).
 */
bool web_tools_is_configured();

/**
 * @brief Run a real-time Google Search grounded query and return a concise factual answer with sources.
 */
String web_search(const String& query);

/**
 * @brief Fetch and extract/summarize content from a specific URL (supports HTML pages, docs, PDFs).
 */
String fetch_webpage(const String& url, const String& question = "");

/**
 * @brief Attach functionDeclarations for `web_search` and `fetch_webpage`.
 */
void web_tools_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute `web_search` or `fetch_webpage`.
 */
String web_tools_execute(const char* name, cJSON* args);
