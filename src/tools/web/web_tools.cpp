#include "web_tools.h"

#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cstring>

#include "libraries/http/http_client.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/tool_utils/tool_utils.h"
#include "libraries/webtime/webtime.h"
#include "tools/errors/errors.h"

namespace {

static const char* GEMINI_HOST = "generativelanguage.googleapis.com";
static const char* DEFAULT_WEB_MODEL = "gemini-flash-latest";

static const char* const kWebTools[] = {"web_search", "fetch_webpage", nullptr};

static const ToolSuiteEntry kWebSuite = {
    "web",
    kWebTools,
    web_tools_is_configured,
    web_tools_add_declarations,
    web_tools_execute,
    UI_FACE_TOOL_WEB,
    12000,
    "You have web tools (web_search, fetch_webpage): use web_search for live Google Search / current news / facts, and fetch_webpage to read or summarize any website URL.",
    nullptr
};

static String s_api_key = "";
static String s_web_model = DEFAULT_WEB_MODEL;
static bool s_configured = false;
static SemaphoreHandle_t s_web_mutex = nullptr;

static void ensure_mutex() {
    if (s_web_mutex == nullptr) {
        s_web_mutex = xSemaphoreCreateMutex();
    }
}

static String strip_html_to_text(const String& html, size_t max_chars = 8192) {
    String out;
    out.reserve((html.length() < max_chars) ? html.length() : max_chars);

    bool in_tag = false;
    bool skip_block = false;
    bool prev_space = true;
    String tag_name;

    for (size_t i = 0; i < html.length() && out.length() < max_chars; ++i) {
        char c = html.charAt(i);
        if (!in_tag && c == '<') {
            in_tag = true;
            tag_name = "";
            continue;
        }
        if (in_tag) {
            if (c == '>') {
                in_tag = false;
                String tl = tag_name;
                tl.trim();
                int sp = tl.indexOf(' ');
                if (sp > 0) tl = tl.substring(0, sp);
                tl.toLowerCase();
                if (tl == "script" || tl == "style" || tl == "noscript" || tl == "svg") {
                    skip_block = true;
                } else if (tl == "/script" || tl == "/style" || tl == "/noscript" || tl == "/svg") {
                    skip_block = false;
                } else if (!skip_block && (tl == "p" || tl == "/p" || tl == "br" || tl == "br/" ||
                                           tl == "li" || tl == "div" || tl == "h1" || tl == "h2" ||
                                           tl == "h3" || tl == "tr")) {
                    if (!out.endsWith("\n")) {
                        out += '\n';
                        prev_space = true;
                    }
                }
            } else if (tag_name.length() < 16) {
                tag_name += c;
            }
            continue;
        }
        if (skip_block) continue;

        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space) {
                out += ' ';
                prev_space = true;
            }
        } else {
            out += c;
            prev_space = false;
        }
    }
    out.trim();
    return out;
}

static bool direct_https_fetch_fallback(const String& raw_url, String& out_text) {
    out_text = "";
    String u = raw_url;
    u.trim();
    if (!u.startsWith("https://")) return false;

    String rest = u.substring(8);
    int slash = rest.indexOf('/');
    String host = (slash >= 0) ? rest.substring(0, slash) : rest;
    String path = (slash >= 0) ? rest.substring(slash) : String("/");
    uint16_t port = 443;
    int colon = host.indexOf(':');
    if (colon > 0) {
        int p = host.substring(colon + 1).toInt();
        if (p > 0 && p <= 65535) port = static_cast<uint16_t>(p);
        host = host.substring(0, colon);
    }
    if (host.length() == 0) return false;

    HttpRequestOptions opts;
    opts.method = "GET";
    opts.host = host.c_str();
    opts.port = port;
    opts.path = path;
    opts.connect_timeout_ms = 10000;
    opts.read_timeout_ms = 15000;
    opts.log_tag = "WebFetch";

    int code = -1;
    String resp;
    if (!http_request(opts, "", code, resp, 49152)) {
        return false;
    }
    out_text = strip_html_to_text(resp, 8192);
    return (out_text.length() > 0);
}

static bool run_grounded_gemini_query(const String& sys_prompt,
                                      const String& user_prompt,
                                      bool enable_search,
                                      bool enable_url_context,
                                      int& out_http_code,
                                      String& out_answer,
                                      String& out_err) {
    out_http_code = -1;
    out_answer = "";
    out_err = "";

    if (WiFi.status() != WL_CONNECTED) {
        out_err = "Wi-Fi is not connected.";
        return false;
    }

    cJSON* req = cJSON_CreateObject();

    cJSON* sys = cJSON_AddObjectToObject(req, "systemInstruction");
    cJSON* sys_parts = cJSON_AddArrayToObject(sys, "parts");
    cJSON* sys_p0 = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_p0, "text", sys_prompt.c_str());
    cJSON_AddItemToArray(sys_parts, sys_p0);

    cJSON* contents = cJSON_AddArrayToObject(req, "contents");
    cJSON* turn = cJSON_CreateObject();
    cJSON_AddStringToObject(turn, "role", "user");
    cJSON* parts = cJSON_AddArrayToObject(turn, "parts");
    cJSON* p0 = cJSON_CreateObject();
    cJSON_AddStringToObject(p0, "text", user_prompt.c_str());
    cJSON_AddItemToArray(parts, p0);
    cJSON_AddItemToArray(contents, turn);

    cJSON* tools = cJSON_AddArrayToObject(req, "tools");
    if (enable_search) {
        cJSON* t_search = cJSON_CreateObject();
        cJSON_AddObjectToObject(t_search, "google_search");
        cJSON_AddItemToArray(tools, t_search);
    }
    if (enable_url_context) {
        cJSON* t_url = cJSON_CreateObject();
        cJSON_AddObjectToObject(t_url, "url_context");
        cJSON_AddItemToArray(tools, t_url);
    }

    char* body_cstr = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body_cstr) {
        out_err = "Failed to serialize web query JSON.";
        return false;
    }
    String body(body_cstr);
    cJSON_free(body_cstr);

    HttpRequestOptions opts;
    opts.method = "POST";
    opts.host = GEMINI_HOST;
    opts.path = "/v1beta/models/" + s_web_model + ":generateContent?key=" + s_api_key;
    opts.content_type = "application/json";
    opts.connect_timeout_ms = 12000;
    opts.read_timeout_ms = 30000;
    opts.log_tag = "Web";

    String resp;
    bool ok = http_request(opts, body, out_http_code, resp, 65536);
    if (!ok) {
        cJSON* err_doc = cJSON_Parse(resp.c_str());
        if (err_doc) {
            cJSON* eobj = cJSON_GetObjectItem(err_doc, "error");
            cJSON* emsg = eobj ? cJSON_GetObjectItem(eobj, "message") : nullptr;
            if (emsg && cJSON_IsString(emsg) && emsg->valuestring) {
                out_err = "HTTP " + String(out_http_code) + ": " + String(emsg->valuestring);
                cJSON_Delete(err_doc);
                return false;
            }
            cJSON_Delete(err_doc);
        }
        out_err = (out_http_code > 0) ? ("HTTP " + String(out_http_code) + ": " + resp.substring(0, 200)) : resp;
        return false;
    }

    cJSON* doc = cJSON_Parse(resp.c_str());
    if (!doc) {
        out_err = "Failed to parse Gemini web response JSON.";
        return false;
    }

    cJSON* cands = cJSON_GetObjectItem(doc, "candidates");
    cJSON* cand0 = (cands && cJSON_IsArray(cands)) ? cJSON_GetArrayItem(cands, 0) : nullptr;
    cJSON* content = cand0 ? cJSON_GetObjectItem(cand0, "content") : nullptr;
    cJSON* rparts = content ? cJSON_GetObjectItem(content, "parts") : nullptr;

    String text_acc;
    if (rparts && cJSON_IsArray(rparts)) {
        int n = cJSON_GetArraySize(rparts);
        for (int i = 0; i < n; ++i) {
            cJSON* part = cJSON_GetArrayItem(rparts, i);
            if (!part) continue;
            cJSON* thought = cJSON_GetObjectItem(part, "thought");
            if (thought && cJSON_IsTrue(thought)) continue;
            cJSON* txt = cJSON_GetObjectItem(part, "text");
            if (txt && cJSON_IsString(txt) && txt->valuestring) {
                if (text_acc.length() > 0) text_acc += "\n";
                text_acc += String(txt->valuestring);
            }
        }
    }

    // Extract up to 5 grounded source titles/URLs if present
    String sources;
    cJSON* gmeta = cand0 ? cJSON_GetObjectItem(cand0, "groundingMetadata") : nullptr;
    cJSON* chunks = gmeta ? cJSON_GetObjectItem(gmeta, "groundingChunks") : nullptr;
    if (chunks && cJSON_IsArray(chunks)) {
        int n = cJSON_GetArraySize(chunks);
        int added = 0;
        for (int i = 0; i < n && added < 5; ++i) {
            cJSON* ch = cJSON_GetArrayItem(chunks, i);
            cJSON* web = ch ? cJSON_GetObjectItem(ch, "web") : nullptr;
            if (!web) continue;
            String title = tool_get_json_string(web, "title");
            String uri = tool_get_json_string(web, "uri");
            if (title.length() > 0 || uri.length() > 0) {
                ++added;
                sources += "- " + (title.length() > 0 ? title : uri);
                if (uri.length() > 0 && title.length() > 0 && !uri.startsWith("https://vertexaisearch.")) {
                    sources += " (" + uri + ")";
                }
                sources += "\n";
            }
        }
    }

    cJSON_Delete(doc);

    text_acc.trim();
    if (text_acc.length() == 0) {
        out_err = "Empty response from grounded web query.";
        return false;
    }

    out_answer = text_acc;
    if (sources.length() > 0) {
        out_answer += "\n\nSources:\n" + sources;
    }
    return true;
}

}  // namespace

bool web_tools_init(const String& api_key, const String& preferred_model) {
    ensure_mutex();
    s_api_key = api_key;
    s_api_key.trim();

    String m = preferred_model;
    m.trim();
    if (m.startsWith("models/")) {
        m.remove(0, 7);
    }
    s_web_model = (m.length() > 0) ? m : String(DEFAULT_WEB_MODEL);
    s_configured = (s_api_key.length() > 0);

    tool_registry_register(kWebSuite);
    PIX_LOGF("[Web] Tools %s (model=%s)\n", s_configured ? "configured" : "disabled", s_web_model.c_str());
    return s_configured;
}

bool web_tools_is_configured() {
    return s_configured;
}

String web_search(const String& query) {
    if (!s_configured) {
        PIX_REPORT_ERROR("Web", 0, "web_search called without GEMINI_API_KEY configured", "");
        return "Error: web search is not configured.";
    }
    String q = query;
    q.trim();
    if (q.length() == 0) {
        return "Error: 'query' is required.";
    }

    String sys = "You are a real-time web research tool for a voice assistant. ";
    if (webtime_is_synced()) {
        sys += "Current date/time: " + webtime_get_formatted("%Y-%m-%d %H:%M") + ". ";
    }
    sys += "Use Google Search (and URL Context when helpful) to return accurate, up-to-date facts, figures, and key details.";

    ensure_mutex();
    if (s_web_mutex) xSemaphoreTake(s_web_mutex, portMAX_DELAY);
    int code = -1;
    String answer, err;
    bool ok = run_grounded_gemini_query(sys, q, true, true, code, answer, err);
    if (s_web_mutex) xSemaphoreGive(s_web_mutex);

    if (!ok) {
        PIX_REPORT_ERROR("Web", code, "Google Search grounded query failed", err + " | query=" + q);
        return "Error: web search failed (" + err + ")";
    }
    return answer;
}

String fetch_webpage(const String& url, const String& question) {
    if (!s_configured) {
        PIX_REPORT_ERROR("Web", 0, "fetch_webpage called without GEMINI_API_KEY configured", "");
        return "Error: webpage fetcher is not configured.";
    }
    String u = url;
    u.trim();
    if (u.length() == 0) {
        return "Error: 'url' is required.";
    }
    if (!u.startsWith("http://") && !u.startsWith("https://")) {
        u = "https://" + u;
    }

    String q = question;
    q.trim();
    String prompt = "Read the webpage at " + u + " using url_context.\n";
    if (q.length() > 0) {
        prompt += "Extract and answer the following from its content: " + q;
    } else {
        prompt += "Return a thorough, structured summary of the page's main content, headings, and key facts.";
    }

    String sys = "Read the requested URL thoroughly using url_context and extract accurate content from the page.";

    ensure_mutex();
    if (s_web_mutex) xSemaphoreTake(s_web_mutex, portMAX_DELAY);
    int code = -1;
    String answer, err;
    bool ok = run_grounded_gemini_query(sys, prompt, true, true, code, answer, err);
    if (!ok) {
        String raw_text;
        if (direct_https_fetch_fallback(u, raw_text)) {
            if (s_web_mutex) xSemaphoreGive(s_web_mutex);
            return "Content fetched from " + u + ":\n" + raw_text;
        }
    }
    if (s_web_mutex) xSemaphoreGive(s_web_mutex);

    if (!ok) {
        PIX_REPORT_ERROR("Web", code, "Failed to fetch or read webpage content", err + " | url=" + u);
        return "Error: failed to read webpage " + u + " (" + err + ")";
    }
    return answer;
}

void web_tools_add_declarations(cJSON* setup_obj) {
    if (!setup_obj || !s_configured) return;

    cJSON* decls = tool_get_or_create_function_declarations(setup_obj);

    // 1. web_search
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "web_search");
        cJSON_AddStringToObject(fn, "description",
                                "Search Google for up-to-date information, news, live facts, URLs, or general web queries.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_q = cJSON_AddObjectToObject(props, "query");
        cJSON_AddStringToObject(p_q, "type", "STRING");
        cJSON_AddStringToObject(p_q, "description", "The search query to look up on Google.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("query"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 2. fetch_webpage
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "fetch_webpage");
        cJSON_AddStringToObject(fn, "description",
                                "Fetch and read the content of a specific website URL (articles, docs, pages, or PDFs).");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_url = cJSON_AddObjectToObject(props, "url");
        cJSON_AddStringToObject(p_url, "type", "STRING");
        cJSON_AddStringToObject(p_url, "description", "The full URL of the website or page to read (e.g. 'https://example.com').");

        cJSON* p_q = cJSON_AddObjectToObject(props, "question");
        cJSON_AddStringToObject(p_q, "type", "STRING");
        cJSON_AddStringToObject(p_q, "description", "Optional specific question or information to extract from the webpage.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("url"));
        cJSON_AddItemToArray(decls, fn);
    }
}

String web_tools_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name.";

    if (strcmp(name, "web_search") == 0) {
        return web_search(tool_get_json_string(args, "query"));
    }
    if (strcmp(name, "fetch_webpage") == 0) {
        return fetch_webpage(tool_get_json_string(args, "url"), tool_get_json_string(args, "question"));
    }
    return String("Error: unknown tool ") + name;
}
