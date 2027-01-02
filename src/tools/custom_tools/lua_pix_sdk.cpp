#include "lua_pix_sdk.h"

#include <SD_MMC.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <esp_heap_caps.h>
#include <lua/lua.hpp>
#include <time.h>

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "internals/audio/audio.h"
#include "internals/pmu/pmu.h"
#include "internals/ssd/ssd.h"
#include "libraries/graphics/graphics.h"
#include "libraries/http/http_client.h"
#include "libraries/webtime/webtime.h"
#include "tools/errors/errors.h"
#include "tools/notes/notes.h"
#include "tools/notifications/notifications.h"
#include "tools/reminders/reminders.h"
#include "tools/timers/timers.h"
#include "ui/face/ui_face.h"

namespace {

static char kSdkCtxRegistryKey = 0;
static const int MAX_JSON_DEPTH = 12;
static const size_t MAX_LUA_HTTP_RESP_BYTES = 48 * 1024;
static const size_t MAX_LUA_FILE_READ_BYTES = 32 * 1024;
static const uint32_t MAX_AUDIO_MS_PER_CALL = 3000;

// Compact 5x7 printable ASCII font (chars 32..126, 5 columns each, LSB = top pixel)
static const uint8_t kFont5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x14,0x08,0x3E,0x08,0x14}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E}, {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01}, {0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F}, {0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63}, {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78}, {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7F}, {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00}, {0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78}, {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38},
    {0x7C,0x14,0x14,0x14,0x08}, {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C}, {0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C}, {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7F,0x00,0x00}, {0x00,0x41,0x36,0x08,0x00}, {0x10,0x08,0x08,0x10,0x08}
};

static LuaSdkContext* get_ctx(lua_State* L) {
    lua_pushlightuserdata(L, &kSdkCtxRegistryKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* ctx = static_cast<LuaSdkContext*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return ctx;
}

static LuaSdkContext* require_live_ctx(lua_State* L, const char* fn_label) {
    LuaSdkContext* ctx = get_ctx(L);
    if (!ctx) {
        luaL_error(L, "%s: missing SDK context", fn_label);
        return nullptr;
    }
    if (ctx->dry_run) {
        luaL_error(L, "%s cannot be called at top-level module scope; move side effects inside execute(args)", fn_label);
        return nullptr;
    }
    if (ctx->deadline_ms != 0 && static_cast<int32_t>(millis() - ctx->deadline_ms) >= 0) {
        luaL_error(L, "%s aborted: script execution timed out", fn_label);
        return nullptr;
    }
    return ctx;
}

static uint32_t remaining_timeout_ms(const LuaSdkContext* ctx, uint32_t preferred_ms) {
    if (!ctx || ctx->deadline_ms == 0) return preferred_ms;
    int32_t rem = static_cast<int32_t>(ctx->deadline_ms - millis());
    if (rem <= 250) return 250;
    uint32_t urem = static_cast<uint32_t>(rem);
    return (preferred_ms < urem) ? preferred_ms : urem;
}

// ============================================================================
// Safe print() -> Serial + Diagnostic Ring Buffer
// ============================================================================

static int l_safe_print(lua_State* L) {
    LuaSdkContext* ctx = get_ctx(L);
    if (ctx && ctx->dry_run) {
        return 0;
    }
    int n = lua_gettop(L);
    String line;
    for (int i = 1; i <= n; ++i) {
        size_t len = 0;
        const char* s = luaL_tolstring(L, i, &len);
        if (i > 1) line += "\t";
        if (s && len > 0) {
            size_t cap = (len > 200) ? 200 : len;
            line.concat(s, static_cast<unsigned int>(cap));
        }
        lua_pop(L, 1);
    }
    PIX_LOGF("[Lua:%s] %s\n", (ctx && ctx->tool_name.length() > 0) ? ctx->tool_name.c_str() : "tool", line.c_str());
    return 0;
}

// ============================================================================
// pix.json (cJSON <-> Lua)
// ============================================================================

static int l_json_decode(lua_State* L) {
    size_t len = 0;
    const char* str = luaL_checklstring(L, 1, &len);
    cJSON* doc = cJSON_ParseWithLength(str, len);
    if (!doc) {
        lua_pushnil(L);
        lua_pushliteral(L, "Invalid JSON string");
        return 2;
    }
    lua_pix_push_cjson(L, doc, 0);
    cJSON_Delete(doc);
    return 1;
}

static int l_json_encode(lua_State* L) {
    luaL_checkany(L, 1);
    cJSON* doc = lua_pix_to_cjson(L, 1, 0);
    if (!doc) {
        return luaL_error(L, "pix.json.encode: failed to serialize value");
    }
    char* str = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if (!str) {
        return luaL_error(L, "pix.json.encode: out of memory");
    }
    lua_pushstring(L, str);
    cJSON_free(str);
    return 1;
}

// ============================================================================
// pix.http (HTTPS & HTTP client)
// ============================================================================

struct ParsedUrl {
    bool is_https = true;
    String host;
    uint16_t port = 443;
    String path = "/";
};

static bool parse_url(const String& raw_url, ParsedUrl& out, String& out_err) {
    String u = raw_url;
    u.trim();
    int scheme_end = u.indexOf("://");
    if (scheme_end <= 0) {
        out_err = "URL must start with https:// or http://";
        return false;
    }
    String scheme = u.substring(0, scheme_end);
    scheme.toLowerCase();
    if (scheme == "https") {
        out.is_https = true;
        out.port = 443;
    } else if (scheme == "http") {
        out.is_https = false;
        out.port = 80;
    } else {
        out_err = "Unsupported URL scheme: " + scheme;
        return false;
    }

    String rest = u.substring(scheme_end + 3);
    int slash = rest.indexOf('/');
    String authority = (slash >= 0) ? rest.substring(0, slash) : rest;
    out.path = (slash >= 0) ? rest.substring(slash) : String("/");

    int colon = authority.indexOf(':');
    if (colon >= 0) {
        out.host = authority.substring(0, colon);
        int p = authority.substring(colon + 1).toInt();
        if (p <= 0 || p > 65535) {
            out_err = "Invalid URL port";
            return false;
        }
        out.port = static_cast<uint16_t>(p);
    } else {
        out.host = authority;
    }
    out.host.trim();
    if (out.host.length() == 0) {
        out_err = "Empty URL host";
        return false;
    }
    return true;
}

static void extract_headers_table(lua_State* L, int idx, String& out_content_type, String& out_auth_bearer, String& out_extra_headers) {
    if (!lua_istable(L, idx)) return;
    int abs_idx = lua_absindex(L, idx);
    lua_pushnil(L);
    while (lua_next(L, abs_idx) != 0) {
        if (lua_type(L, -2) == LUA_TSTRING && lua_isstring(L, -1)) {
            String k = String(lua_tostring(L, -2));
            String v = String(lua_tostring(L, -1));
            k.replace("\r", "");
            k.replace("\n", "");
            v.replace("\r", "");
            v.replace("\n", "");
            String kl = k;
            kl.toLowerCase();
            if (kl == "content-type") {
                out_content_type = v;
            } else if (kl == "authorization" && v.startsWith("Bearer ")) {
                out_auth_bearer = v.substring(7);
            } else {
                out_extra_headers += k + ": " + v + "\r\n";
            }
        }
        lua_pop(L, 1);
    }
}

static bool plain_http_request(const ParsedUrl& url,
                               const char* method,
                               const String& content_type,
                               const String& auth_bearer,
                               const String& extra_headers,
                               const String& body,
                               uint32_t timeout_ms,
                               int& out_code,
                               String& out_resp) {
    out_code = -1;
    out_resp = "";
    if (WiFi.status() != WL_CONNECTED) {
        out_resp = "WiFi not connected";
        return false;
    }

    WiFiClient client;
    if (!client.connect(url.host.c_str(), url.port, timeout_ms)) {
        out_resp = "TCP connect failed to " + url.host;
        return false;
    }

    String req;
    req.reserve(256 + url.path.length() + extra_headers.length());
    req += method;
    req += " ";
    req += url.path;
    req += " HTTP/1.1\r\nHost: ";
    req += url.host;
    req += "\r\nUser-Agent: ESP32-Pix/1.0\r\nConnection: close\r\n";
    if (auth_bearer.length() > 0) {
        req += "Authorization: Bearer " + auth_bearer + "\r\n";
    }
    if (content_type.length() > 0) {
        req += "Content-Type: " + content_type + "\r\n";
    }
    if (extra_headers.length() > 0) {
        req += extra_headers;
    }
    if (body.length() > 0 || strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0 || strcmp(method, "PATCH") == 0) {
        req += "Content-Length: " + String(body.length()) + "\r\n";
    }
    req += "\r\n";

    client.print(req);
    if (body.length() > 0) {
        client.write(reinterpret_cast<const uint8_t*>(body.c_str()), body.length());
    }
    client.flush();

    uint32_t start = millis();
    String status_line;
    while (millis() - start < timeout_ms) {
        if (client.available() > 0) {
            int c = client.read();
            if (c == '\n') break;
            if (c >= 0 && c != '\r' && status_line.length() < 256) status_line += static_cast<char>(c);
        } else if (!client.connected()) {
            break;
        } else {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    int sp = status_line.indexOf(' ');
    if (sp > 0) out_code = status_line.substring(sp + 1).toInt();

    // Skip headers until blank line
    String hdr_line;
    while (millis() - start < timeout_ms) {
        if (client.available() > 0) {
            int c = client.read();
            if (c == '\n') {
                if (hdr_line.length() == 0) break;
                hdr_line = "";
            } else if (c >= 0 && c != '\r' && hdr_line.length() < 1024) {
                hdr_line += static_cast<char>(c);
            }
        } else if (!client.connected()) {
            break;
        } else {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    uint8_t buf[512];
    while ((client.connected() || client.available() > 0) && (millis() - start < timeout_ms)) {
        int avail = client.available();
        if (avail > 0) {
            size_t want = (avail > static_cast<int>(sizeof(buf))) ? sizeof(buf) : static_cast<size_t>(avail);
            int r = client.read(buf, want);
            if (r > 0) {
                for (int i = 0; i < r && out_resp.length() < MAX_LUA_HTTP_RESP_BYTES; ++i) {
                    out_resp += static_cast<char>(buf[i]);
                }
                start = millis();
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    client.stop();
    return (out_code >= 200 && out_code < 300);
}

static int push_http_result(lua_State* L, bool ok, int status, const String& body, const String& err_msg) {
    lua_newtable(L);
    lua_pushboolean(L, ok ? 1 : 0);
    lua_setfield(L, -2, "ok");
    lua_pushinteger(L, status);
    lua_setfield(L, -2, "status");
    lua_pushlstring(L, body.c_str(), body.length());
    lua_setfield(L, -2, "body");
    if (!ok && err_msg.length() > 0) {
        lua_pushlstring(L, err_msg.c_str(), err_msg.length());
        lua_setfield(L, -2, "error");
    }
    return 1;
}

static int execute_lua_http(lua_State* L,
                            LuaSdkContext* ctx,
                            const String& method_str,
                            const String& url_str,
                            const String& body,
                            const String& content_type,
                            const String& auth_bearer,
                            const String& extra_headers,
                            uint32_t req_timeout_ms) {
    ParsedUrl url;
    String url_err;
    if (!parse_url(url_str, url, url_err)) {
        return push_http_result(L, false, -1, "", url_err);
    }

    uint32_t clamped_ms = remaining_timeout_ms(ctx, req_timeout_ms);
    int status = -1;
    String resp;
    bool ok = false;

    String up_method = method_str;
    up_method.trim();
    up_method.toUpperCase();
    if (up_method.length() == 0) up_method = "GET";

    if (url.is_https) {
        HttpRequestOptions opts;
        opts.method = up_method.c_str();
        opts.host = url.host.c_str();
        opts.port = url.port;
        opts.path = url.path;
        opts.auth_bearer = auth_bearer;
        opts.content_type = content_type;
        opts.extra_headers = extra_headers;
        opts.connect_timeout_ms = (clamped_ms < 8000) ? clamped_ms : 8000;
        opts.read_timeout_ms = clamped_ms;
        opts.log_tag = "LuaHTTP";
        ok = http_request(opts, body, status, resp, MAX_LUA_HTTP_RESP_BYTES);
    } else {
        ok = plain_http_request(url, up_method.c_str(), content_type, auth_bearer, extra_headers, body, clamped_ms, status, resp);
    }

    String err_msg = (!ok && status <= 0) ? resp : ((!ok) ? ("HTTP " + String(status)) : String(""));
    return push_http_result(L, ok, status, resp, err_msg);
}

static int l_http_get(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.http.get");
    String url = String(luaL_checkstring(L, 1));
    String ct, bearer, extra;
    if (lua_gettop(L) >= 2 && lua_istable(L, 2)) {
        extract_headers_table(L, 2, ct, bearer, extra);
    }
    return execute_lua_http(L, ctx, "GET", url, "", ct, bearer, extra, 10000);
}

static int l_http_post(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.http.post");
    String url = String(luaL_checkstring(L, 1));
    String body = lua_isstring(L, 2) ? String(lua_tostring(L, 2)) : String("");
    String ct = (lua_gettop(L) >= 3 && lua_isstring(L, 3)) ? String(lua_tostring(L, 3)) : String("application/json");
    String bearer, extra;
    if (lua_gettop(L) >= 4 && lua_istable(L, 4)) {
        extract_headers_table(L, 4, ct, bearer, extra);
    }
    return execute_lua_http(L, ctx, "POST", url, body, ct, bearer, extra, 10000);
}

static int l_http_request(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.http.request");
    luaL_checktype(L, 1, LUA_TTABLE);

    lua_getfield(L, 1, "url");
    if (!lua_isstring(L, -1)) {
        return luaL_error(L, "pix.http.request: opts.url string is required");
    }
    String url = String(lua_tostring(L, -1));
    lua_pop(L, 1);

    lua_getfield(L, 1, "method");
    String method = lua_isstring(L, -1) ? String(lua_tostring(L, -1)) : String("GET");
    lua_pop(L, 1);

    lua_getfield(L, 1, "body");
    String body = lua_isstring(L, -1) ? String(lua_tostring(L, -1)) : String("");
    lua_pop(L, 1);

    lua_getfield(L, 1, "content_type");
    String ct = lua_isstring(L, -1) ? String(lua_tostring(L, -1)) : String("");
    lua_pop(L, 1);

    lua_getfield(L, 1, "timeout_ms");
    uint32_t timeout_ms = lua_isnumber(L, -1) ? static_cast<uint32_t>(lua_tointeger(L, -1)) : 10000;
    if (timeout_ms < 500) timeout_ms = 500;
    lua_pop(L, 1);

    String bearer, extra;
    lua_getfield(L, 1, "headers");
    if (lua_istable(L, -1)) {
        extract_headers_table(L, -1, ct, bearer, extra);
    }
    lua_pop(L, 1);

    if (ct.length() == 0 && body.length() > 0) {
        ct = "application/json";
    }
    return execute_lua_http(L, ctx, method, url, body, ct, bearer, extra, timeout_ms);
}

static int l_http_url_encode(lua_State* L) {
    const char* s = luaL_checkstring(L, 1);
    String enc = http_url_encode(String(s));
    lua_pushlstring(L, enc.c_str(), enc.length());
    return 1;
}

// ============================================================================
// pix.store (Per-tool persistent JSON KV store in /custom_tools/<name>/data.json)
// ============================================================================

static String store_path_for_tool(const LuaSdkContext* ctx) {
    return String("/custom_tools/") + ctx->tool_name + "/data.json";
}

static cJSON* load_store_doc(const LuaSdkContext* ctx) {
    String path = store_path_for_tool(ctx);
    if (!SD_MMC.exists(path.c_str())) {
        return cJSON_CreateObject();
    }
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        return cJSON_CreateObject();
    }
    String content;
    size_t sz = f.size();
    if (sz > 0 && sz <= MAX_LUA_FILE_READ_BYTES) {
        content.reserve(sz + 1);
        while (f.available()) content += static_cast<char>(f.read());
    }
    f.close();

    cJSON* doc = (content.length() > 0) ? cJSON_Parse(content.c_str()) : nullptr;
    if (!doc || !cJSON_IsObject(doc)) {
        if (doc) cJSON_Delete(doc);
        return cJSON_CreateObject();
    }
    return doc;
}

static bool save_store_doc(const LuaSdkContext* ctx, cJSON* doc) {
    String dir = String("/custom_tools/") + ctx->tool_name;
    if (!SD_MMC.exists("/custom_tools")) SD_MMC.mkdir("/custom_tools");
    if (!SD_MMC.exists(dir.c_str())) SD_MMC.mkdir(dir.c_str());

    char* str = cJSON_Print(doc);
    if (!str) return false;
    String path = store_path_for_tool(ctx);
    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) {
        cJSON_free(str);
        return false;
    }
    size_t len = strlen(str);
    size_t w = f.write(reinterpret_cast<const uint8_t*>(str), len);
    f.flush();
    f.close();
    cJSON_free(str);
    return (w == len);
}

static int l_store_get(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.store.get");
    const char* key = luaL_checkstring(L, 1);
    cJSON* doc = load_store_doc(ctx);
    cJSON* item = cJSON_GetObjectItemCaseSensitive(doc, key);
    if (!item) {
        cJSON_Delete(doc);
        if (lua_gettop(L) >= 2) {
            lua_pushvalue(L, 2);
        } else {
            lua_pushnil(L);
        }
        return 1;
    }
    lua_pix_push_cjson(L, item, 0);
    cJSON_Delete(doc);
    return 1;
}

static int l_store_set(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.store.set");
    const char* key = luaL_checkstring(L, 1);
    luaL_checkany(L, 2);
    cJSON* doc = load_store_doc(ctx);
    if (lua_isnil(L, 2)) {
        cJSON_DeleteItemFromObjectCaseSensitive(doc, key);
    } else {
        cJSON* val = lua_pix_to_cjson(L, 2, 0);
        if (val) {
            if (cJSON_GetObjectItemCaseSensitive(doc, key)) {
                cJSON_ReplaceItemInObjectCaseSensitive(doc, key, val);
            } else {
                cJSON_AddItemToObject(doc, key, val);
            }
        }
    }
    bool ok = save_store_doc(ctx, doc);
    cJSON_Delete(doc);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_store_delete(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.store.delete");
    const char* key = luaL_checkstring(L, 1);
    cJSON* doc = load_store_doc(ctx);
    cJSON_DeleteItemFromObjectCaseSensitive(doc, key);
    bool ok = save_store_doc(ctx, doc);
    cJSON_Delete(doc);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_store_all(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.store.all");
    cJSON* doc = load_store_doc(ctx);
    lua_pix_push_cjson(L, doc, 0);
    cJSON_Delete(doc);
    return 1;
}

static int l_store_clear(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.store.clear");
    cJSON* doc = cJSON_CreateObject();
    bool ok = save_store_doc(ctx, doc);
    cJSON_Delete(doc);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// ============================================================================
// pix.fs (Sandboxed SD card access: /custom_data/ & /custom_tools/<tool_name>/)
// ============================================================================

static bool normalize_sandbox_path(const LuaSdkContext* ctx, const String& raw, bool for_write, String& out_path, String& out_err) {
    String p = raw;
    p.trim();
    p.replace('\\', '/');
    if (p.length() == 0) {
        out_err = "Empty file path";
        return false;
    }
    if (!p.startsWith("/")) {
        p = String("/custom_data/") + p;
    }
    while (p.indexOf("//") >= 0) {
        p.replace("//", "/");
    }
    if (p.indexOf("..") >= 0) {
        out_err = "Path traversal ('..') is forbidden";
        return false;
    }

    String own_dir = String("/custom_tools/") + ctx->tool_name + "/";
    String own_root = String("/custom_tools/") + ctx->tool_name;
    bool in_custom_data = (p == "/custom_data") || p.startsWith("/custom_data/");
    bool in_own_tool = (p == own_root) || p.startsWith(own_dir);
    bool in_notes = (p == "/setup/notes") || p.startsWith("/setup/notes/");

    if (for_write) {
        if (!in_custom_data && !in_own_tool) {
            out_err = "Writes are restricted to /custom_data/ and " + own_dir;
            return false;
        }
        if (p == own_dir + "manifest.json" || p == own_dir + "tool.lua") {
            out_err = "Cannot overwrite tool manifest.json or tool.lua via pix.fs";
            return false;
        }
    } else {
        if (!in_custom_data && !in_own_tool && !in_notes) {
            out_err = "Reads are restricted to /custom_data/, " + own_dir + ", and /setup/notes/";
            return false;
        }
    }

    out_path = p;
    return true;
}

static int l_fs_read(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.fs.read");
    String path, err;
    if (!normalize_sandbox_path(ctx, String(luaL_checkstring(L, 1)), false, path, err)) {
        lua_pushnil(L);
        lua_pushlstring(L, err.c_str(), err.length());
        return 2;
    }
    if (!SD_MMC.exists(path.c_str())) {
        lua_pushnil(L);
        lua_pushliteral(L, "File not found");
        return 2;
    }
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        lua_pushnil(L);
        lua_pushliteral(L, "Cannot open file");
        return 2;
    }
    size_t to_read = f.size();
    if (to_read > MAX_LUA_FILE_READ_BYTES) to_read = MAX_LUA_FILE_READ_BYTES;
    String out;
    out.reserve(to_read + 1);
    while (f.available() && out.length() < to_read) {
        out += static_cast<char>(f.read());
    }
    f.close();
    lua_pushlstring(L, out.c_str(), out.length());
    return 1;
}

static int l_fs_write(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.fs.write");
    String path, err;
    if (!normalize_sandbox_path(ctx, String(luaL_checkstring(L, 1)), true, path, err)) {
        lua_pushboolean(L, 0);
        lua_pushlstring(L, err.c_str(), err.length());
        return 2;
    }
    size_t data_len = 0;
    const char* data = luaL_checklstring(L, 2, &data_len);
    bool append = lua_toboolean(L, 3) != 0;

    if (!SD_MMC.exists("/custom_data")) SD_MMC.mkdir("/custom_data");
    // Ensure parent directory exists if nested one level inside /custom_data/
    int last_slash = path.lastIndexOf('/');
    if (last_slash > 1) {
        String parent = path.substring(0, last_slash);
        if (!SD_MMC.exists(parent.c_str())) {
            SD_MMC.mkdir(parent.c_str());
        }
    }

    const char* mode = (append && SD_MMC.exists(path.c_str())) ? FILE_APPEND : FILE_WRITE;
    File f = SD_MMC.open(path.c_str(), mode);
    if (!f) {
        lua_pushboolean(L, 0);
        lua_pushliteral(L, "Failed to open file for writing");
        return 2;
    }
    size_t w = f.write(reinterpret_cast<const uint8_t*>(data), data_len);
    f.flush();
    f.close();
    lua_pushboolean(L, (w == data_len) ? 1 : 0);
    return 1;
}

static int l_fs_exists(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.fs.exists");
    String path, err;
    if (!normalize_sandbox_path(ctx, String(luaL_checkstring(L, 1)), false, path, err)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushboolean(L, SD_MMC.exists(path.c_str()) ? 1 : 0);
    return 1;
}

static int l_fs_list(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.fs.list");
    String raw = (lua_gettop(L) >= 1 && lua_isstring(L, 1)) ? String(lua_tostring(L, 1)) : String("/custom_data");
    String path, err;
    if (!normalize_sandbox_path(ctx, raw, false, path, err)) {
        lua_newtable(L);
        return 1;
    }
    lua_newtable(L);
    if (!SD_MMC.exists(path.c_str())) return 1;
    File dir = SD_MMC.open(path.c_str());
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return 1;
    }
    int idx = 1;
    File entry = dir.openNextFile();
    while (entry) {
        String fname = String(entry.name());
        int slash = fname.lastIndexOf('/');
        if (slash >= 0) fname = fname.substring(slash + 1);
        lua_pushlstring(L, fname.c_str(), fname.length());
        lua_rawseti(L, -2, idx++);
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return 1;
}

static int l_fs_remove(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.fs.remove");
    String path, err;
    if (!normalize_sandbox_path(ctx, String(luaL_checkstring(L, 1)), true, path, err)) {
        lua_pushboolean(L, 0);
        lua_pushlstring(L, err.c_str(), err.length());
        return 2;
    }
    bool ok = SD_MMC.exists(path.c_str()) && SD_MMC.remove(path.c_str());
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// ============================================================================
// pix.config, pix.time, pix.device, pix.audio, & Pix Ecosystem Bridges
// ============================================================================

static int l_config_get(lua_State* L) {
    require_live_ctx(L, "pix.config.get");
    const char* key = luaL_checkstring(L, 1);
    String def = (lua_gettop(L) >= 2 && lua_isstring(L, 2)) ? String(lua_tostring(L, 2)) : String("");
    if (ssd_is_protected_config_key(String(key))) {
        lua_pushnil(L);
        lua_pushliteral(L, "Access to protected system credential denied");
        return 2;
    }
    String val = ssd_get_safe_custom_config(String(key), def);
    if (val.length() == 0 && (lua_gettop(L) < 2 || lua_isnil(L, 2))) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, val.c_str(), val.length());
    return 1;
}

static int l_time_now(lua_State* L) {
    const char* fmt = luaL_optstring(L, 1, "%Y-%m-%d %H:%M:%S");
    String s = webtime_get_formatted(fmt);
    lua_pushlstring(L, s.c_str(), s.length());
    return 1;
}

static int l_time_epoch(lua_State* L) {
    lua_pushinteger(L, static_cast<lua_Integer>(time(nullptr)));
    return 1;
}

static int l_time_synced(lua_State* L) {
    lua_pushboolean(L, webtime_is_synced() ? 1 : 0);
    return 1;
}

static int l_time_parts(lua_State* L) {
    time_t now = time(nullptr);
    struct tm t{};
    localtime_r(&now, &t);
    lua_newtable(L);
    lua_pushinteger(L, t.tm_year + 1900); lua_setfield(L, -2, "year");
    lua_pushinteger(L, t.tm_mon + 1);     lua_setfield(L, -2, "month");
    lua_pushinteger(L, t.tm_mday);        lua_setfield(L, -2, "day");
    lua_pushinteger(L, t.tm_hour);        lua_setfield(L, -2, "hour");
    lua_pushinteger(L, t.tm_min);         lua_setfield(L, -2, "min");
    lua_pushinteger(L, t.tm_sec);         lua_setfield(L, -2, "sec");
    lua_pushinteger(L, t.tm_wday + 1);    lua_setfield(L, -2, "wday");
    return 1;
}

static int l_device_info(lua_State* L) {
    require_live_ctx(L, "pix.device.info");
    bool wifi_up = (WiFi.status() == WL_CONNECTED);
    String ip = wifi_up ? WiFi.localIP().toString() : String("0.0.0.0");

    lua_newtable(L);
    lua_pushinteger(L, SCREEN_WIDTH);  lua_setfield(L, -2, "screen_width");
    lua_pushinteger(L, SCREEN_HEIGHT); lua_setfield(L, -2, "screen_height");
    lua_pushinteger(L, PMU.isBatteryConnect() ? PMU.getBatteryPercent() : -1);
    lua_setfield(L, -2, "battery_percent");
    lua_pushinteger(L, PMU.isBatteryConnect() ? PMU.getBattVoltage() : 0);
    lua_setfield(L, -2, "battery_mv");
    lua_pushboolean(L, PMU.isCharging() ? 1 : 0);
    lua_setfield(L, -2, "charging");
    lua_pushboolean(L, PMU.isVbusIn() ? 1 : 0);
    lua_setfield(L, -2, "usb_plugged");
    lua_pushboolean(L, wifi_up ? 1 : 0);
    lua_setfield(L, -2, "wifi_connected");
    lua_pushinteger(L, wifi_up ? WiFi.RSSI() : 0);
    lua_setfield(L, -2, "wifi_rssi");
    lua_pushlstring(L, ip.c_str(), ip.length());
    lua_setfield(L, -2, "ip");
    lua_pushinteger(L, static_cast<lua_Integer>(ESP.getFreeHeap()));
    lua_setfield(L, -2, "free_heap");
    lua_pushinteger(L, static_cast<lua_Integer>(ESP.getFreePsram()));
    lua_setfield(L, -2, "free_psram");
    lua_pushinteger(L, static_cast<lua_Integer>(millis()));
    lua_setfield(L, -2, "uptime_ms");
    return 1;
}

static int l_audio_beep(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.audio.beep");
    int freq = static_cast<int>(luaL_optinteger(L, 1, 1000));
    int dur = static_cast<int>(luaL_optinteger(L, 2, 150));
    if (freq < 80) freq = 80;
    if (freq > 8000) freq = 8000;
    if (dur < 10) dur = 10;
    if (dur > 1500) dur = 1500;
    if (ctx->audio_ms_used + static_cast<uint32_t>(dur) <= MAX_AUDIO_MS_PER_CALL) {
        ctx->audio_ms_used += static_cast<uint32_t>(dur);
        audio_beep(static_cast<uint16_t>(freq), static_cast<uint32_t>(dur));
    }
    return 0;
}

static int l_audio_melody(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.audio.melody");
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_Integer n = luaL_len(L, 1);
    if (n > 24) n = 24;
    for (lua_Integer i = 1; i <= n; ++i) {
        lua_rawgeti(L, 1, i);
        if (lua_istable(L, -1)) {
            lua_rawgeti(L, -1, 1);
            lua_rawgeti(L, -2, 2);
            int freq = static_cast<int>(luaL_optinteger(L, -2, 0));
            int dur = static_cast<int>(luaL_optinteger(L, -1, 100));
            lua_pop(L, 2);
            if (dur < 10) dur = 10;
            if (dur > 800) dur = 800;
            if (ctx->audio_ms_used + static_cast<uint32_t>(dur) > MAX_AUDIO_MS_PER_CALL) {
                lua_pop(L, 1);
                break;
            }
            ctx->audio_ms_used += static_cast<uint32_t>(dur);
            if (freq >= 80 && freq <= 8000) {
                audio_beep(static_cast<uint16_t>(freq), static_cast<uint32_t>(dur));
            } else {
                vTaskDelay(pdMS_TO_TICKS(dur));
            }
        }
        lua_pop(L, 1);
    }
    return 0;
}

static int l_audio_set_volume(lua_State* L) {
    require_live_ctx(L, "pix.audio.set_volume");
    int vol = static_cast<int>(luaL_checkinteger(L, 1));
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    audio_set_volume(static_cast<uint8_t>(vol));
    return 0;
}

static int l_notes_list(lua_State* L) {
    require_live_ctx(L, "pix.notes.list");
    String res = list_notes();
    lua_pushlstring(L, res.c_str(), res.length());
    return 1;
}

static int l_notes_read(lua_State* L) {
    require_live_ctx(L, "pix.notes.read");
    String res = read_note(String(luaL_checkstring(L, 1)));
    lua_pushlstring(L, res.c_str(), res.length());
    return 1;
}

static int l_notes_write(lua_State* L) {
    require_live_ctx(L, "pix.notes.write");
    String name = String(luaL_checkstring(L, 1));
    String content = String(luaL_checkstring(L, 2));
    bool append = lua_toboolean(L, 3) != 0;
    lua_pushboolean(L, write_note(name, content, append) ? 1 : 0);
    return 1;
}

static int l_timers_add(lua_State* L) {
    require_live_ctx(L, "pix.timers.add");
    String name = String(luaL_checkstring(L, 1));
    int secs = static_cast<int>(luaL_checkinteger(L, 2));
    String res = add_timer(name, secs, "");
    lua_pushlstring(L, res.c_str(), res.length());
    return 1;
}

static int l_timers_list(lua_State* L) {
    require_live_ctx(L, "pix.timers.list");
    String res = list_timers();
    lua_pushlstring(L, res.c_str(), res.length());
    return 1;
}

static int l_timers_remove(lua_State* L) {
    require_live_ctx(L, "pix.timers.remove");
    lua_pushboolean(L, remove_timer(String(luaL_checkstring(L, 1))) ? 1 : 0);
    return 1;
}

static int l_reminders_add(lua_State* L) {
    require_live_ctx(L, "pix.reminders.add");
    String name = String(luaL_checkstring(L, 1));
    String text = String(luaL_checkstring(L, 2));
    String date = String(luaL_checkstring(L, 3));
    String res = add_reminder(name, text, date);
    lua_pushlstring(L, res.c_str(), res.length());
    return 1;
}

static int l_reminders_list(lua_State* L) {
    require_live_ctx(L, "pix.reminders.list");
    String res = list_reminders();
    lua_pushlstring(L, res.c_str(), res.length());
    return 1;
}

static int l_reminders_remove(lua_State* L) {
    require_live_ctx(L, "pix.reminders.remove");
    lua_pushboolean(L, remove_reminder(String(luaL_checkstring(L, 1))) ? 1 : 0);
    return 1;
}

static int l_pix_notify(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.notify");
    String title = String(luaL_checkstring(L, 1));
    String msg = String(luaL_optstring(L, 2, ""));
    bool ok = notifications_push_custom(ctx->tool_name, title, msg);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// ============================================================================
// pix.screen (Thread-safe 368x448 RGB565 PSRAM AMOLED Canvas)
// ============================================================================

static inline uint16_t rgb888_to_565_swapped(uint32_t rgb) {
    uint8_t r = static_cast<uint8_t>((rgb >> 16) & 0xFF);
    uint8_t g = static_cast<uint8_t>((rgb >> 8) & 0xFF);
    uint8_t b = static_cast<uint8_t>(rgb & 0xFF);
    uint16_t c = static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return static_cast<uint16_t>((c >> 8) | (c << 8));
}

static uint16_t parse_color_arg(lua_State* L, int idx, uint32_t default_rgb = 0xFFFFFF) {
    if (lua_gettop(L) < idx || lua_isnil(L, idx)) {
        return rgb888_to_565_swapped(default_rgb);
    }
    if (lua_type(L, idx) == LUA_TNUMBER) {
        return rgb888_to_565_swapped(static_cast<uint32_t>(lua_tointeger(L, idx)));
    }
    if (lua_type(L, idx) == LUA_TSTRING) {
        const char* s = lua_tostring(L, idx);
        if (s) {
            if (*s == '#') ++s;
            else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
            uint32_t val = static_cast<uint32_t>(strtoul(s, nullptr, 16));
            return rgb888_to_565_swapped(val);
        }
    }
    return rgb888_to_565_swapped(default_rgb);
}

static uint16_t* ensure_canvas(lua_State* L, LuaSdkContext* ctx) {
    if (!ctx->canvas_buf) {
        size_t bytes = static_cast<size_t>(SCREEN_WIDTH) * SCREEN_HEIGHT * sizeof(uint16_t);
        ctx->canvas_buf = static_cast<uint16_t*>(heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!ctx->canvas_buf) {
            luaL_error(L, "pix.screen: failed to allocate PSRAM framebuffer");
            return nullptr;
        }
    }
    return ctx->canvas_buf;
}

static inline void put_px(uint16_t* buf, int x, int y, uint16_t c565) {
    if (x >= 0 && x < SCREEN_WIDTH && y >= 0 && y < SCREEN_HEIGHT) {
        buf[y * SCREEN_WIDTH + x] = c565;
    }
}

static void fill_span(uint16_t* buf, int x0, int x1, int y, uint16_t c565) {
    if (y < 0 || y >= SCREEN_HEIGHT) return;
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (x1 < 0 || x0 >= SCREEN_WIDTH) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= SCREEN_WIDTH) x1 = SCREEN_WIDTH - 1;
    uint16_t* row = buf + y * SCREEN_WIDTH;
    for (int x = x0; x <= x1; ++x) row[x] = c565;
}

static void draw_filled_rect_clipped(uint16_t* buf, int x, int y, int w, int h, uint16_t c565, int radius = 0) {
    if (w <= 0 || h <= 0) return;
    if (radius < 0) radius = 0;
    int max_r = (w < h ? w : h) / 2;
    if (radius > max_r) radius = max_r;

    for (int dy = 0; dy < h; ++dy) {
        int inset = 0;
        if (radius > 0) {
            int ry = -1;
            if (dy < radius) ry = radius - 1 - dy;
            else if (dy >= h - radius) ry = dy - (h - radius);
            if (ry >= 0) {
                int dx_max = static_cast<int>(sqrtf(static_cast<float>(radius * radius - ry * ry)));
                inset = radius - dx_max;
            }
        }
        fill_span(buf, x + inset, x + w - 1 - inset, y + dy, c565);
    }
}

static void draw_thick_line(uint16_t* buf, int x0, int y0, int x1, int y1, uint16_t c565, int thickness) {
    if (thickness < 1) thickness = 1;
    if (thickness > 16) thickness = 16;
    int dx = abs(x1 - x0), sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0), sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    int half = thickness / 2;

    while (true) {
        if (thickness == 1) {
            put_px(buf, x0, y0, c565);
        } else {
            draw_filled_rect_clipped(buf, x0 - half, y0 - half, thickness, thickness, c565, 0);
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static int l_screen_clear(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.clear");
    uint16_t* buf = ensure_canvas(L, ctx);
    uint16_t c565 = parse_color_arg(L, 1, 0x000000);
    size_t total = static_cast<size_t>(SCREEN_WIDTH) * SCREEN_HEIGHT;
    for (size_t i = 0; i < total; ++i) buf[i] = c565;
    return 0;
}

static int l_screen_pixel(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.pixel");
    uint16_t* buf = ensure_canvas(L, ctx);
    int x = static_cast<int>(luaL_checkinteger(L, 1));
    int y = static_cast<int>(luaL_checkinteger(L, 2));
    uint16_t c565 = parse_color_arg(L, 3, 0xFFFFFF);
    put_px(buf, x, y, c565);
    return 0;
}

static int l_screen_line(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.line");
    uint16_t* buf = ensure_canvas(L, ctx);
    int x0 = static_cast<int>(luaL_checkinteger(L, 1));
    int y0 = static_cast<int>(luaL_checkinteger(L, 2));
    int x1 = static_cast<int>(luaL_checkinteger(L, 3));
    int y1 = static_cast<int>(luaL_checkinteger(L, 4));
    uint16_t c565 = parse_color_arg(L, 5, 0xFFFFFF);
    int thick = static_cast<int>(luaL_optinteger(L, 6, 1));
    draw_thick_line(buf, x0, y0, x1, y1, c565, thick);
    return 0;
}

static int l_screen_rect(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.rect");
    uint16_t* buf = ensure_canvas(L, ctx);
    int x = static_cast<int>(luaL_checkinteger(L, 1));
    int y = static_cast<int>(luaL_checkinteger(L, 2));
    int w = static_cast<int>(luaL_checkinteger(L, 3));
    int h = static_cast<int>(luaL_checkinteger(L, 4));
    uint16_t c565 = parse_color_arg(L, 5, 0xFFFFFF);
    bool filled = (lua_gettop(L) < 6 || lua_isnil(L, 6)) ? true : (lua_toboolean(L, 6) != 0);
    int radius = static_cast<int>(luaL_optinteger(L, 7, 0));

    if (w <= 0 || h <= 0) return 0;
    if (filled) {
        draw_filled_rect_clipped(buf, x, y, w, h, c565, radius);
    } else {
        fill_span(buf, x, x + w - 1, y, c565);
        fill_span(buf, x, x + w - 1, y + h - 1, c565);
        for (int dy = 0; dy < h; ++dy) {
            put_px(buf, x, y + dy, c565);
            put_px(buf, x + w - 1, y + dy, c565);
        }
    }
    return 0;
}

static int l_screen_circle(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.circle");
    uint16_t* buf = ensure_canvas(L, ctx);
    int cx = static_cast<int>(luaL_checkinteger(L, 1));
    int cy = static_cast<int>(luaL_checkinteger(L, 2));
    int r = static_cast<int>(luaL_checkinteger(L, 3));
    uint16_t c565 = parse_color_arg(L, 4, 0xFFFFFF);
    bool filled = (lua_gettop(L) < 5 || lua_isnil(L, 5)) ? true : (lua_toboolean(L, 5) != 0);
    if (r <= 0) return 0;

    for (int dy = -r; dy <= r; ++dy) {
        int dx = static_cast<int>(sqrtf(static_cast<float>(r * r - dy * dy)));
        if (filled) {
            fill_span(buf, cx - dx, cx + dx, cy + dy, c565);
        } else {
            put_px(buf, cx - dx, cy + dy, c565);
            put_px(buf, cx + dx, cy + dy, c565);
            put_px(buf, cx + dy, cy - dx, c565);
            put_px(buf, cx + dy, cy + dx, c565);
        }
    }
    return 0;
}

static int l_screen_progress(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.progress");
    uint16_t* buf = ensure_canvas(L, ctx);
    int x = static_cast<int>(luaL_checkinteger(L, 1));
    int y = static_cast<int>(luaL_checkinteger(L, 2));
    int w = static_cast<int>(luaL_checkinteger(L, 3));
    int h = static_cast<int>(luaL_checkinteger(L, 4));
    float ratio = static_cast<float>(luaL_checknumber(L, 5));
    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;
    uint16_t fg = parse_color_arg(L, 6, 0x00FF88);
    uint16_t bg = parse_color_arg(L, 7, 0x222222);

    int radius = h / 2;
    draw_filled_rect_clipped(buf, x, y, w, h, bg, radius);
    int fill_w = static_cast<int>(ratio * static_cast<float>(w) + 0.5f);
    if (fill_w > 0) {
        draw_filled_rect_clipped(buf, x, y, fill_w, h, fg, radius);
    }
    return 0;
}

static void draw_text_line(uint16_t* buf, int x, int y, const char* str, size_t len, uint16_t c565, int scale, int align_mode) {
    int char_adv = 6 * scale;
    int line_w = (len > 0) ? (static_cast<int>(len) * char_adv - scale) : 0;
    int cur_x = x;
    if (align_mode == 1) cur_x = x - line_w / 2;       // center
    else if (align_mode == 2) cur_x = x - line_w;      // right

    for (size_t i = 0; i < len; ++i) {
        unsigned char uc = static_cast<unsigned char>(str[i]);
        if (uc < 32 || uc > 126) uc = '?';
        const uint8_t* glyph = kFont5x7[uc - 32];
        for (int col = 0; col < 5; ++col) {
            uint8_t bits = glyph[col];
            if (bits == 0) continue;
            for (int row = 0; row < 7; ++row) {
                if (bits & (1 << row)) {
                    if (scale == 1) {
                        put_px(buf, cur_x + col, y + row, c565);
                    } else {
                        draw_filled_rect_clipped(buf, cur_x + col * scale, y + row * scale, scale, scale, c565, 0);
                    }
                }
            }
        }
        cur_x += char_adv;
    }
}

static int l_screen_text(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.text");
    uint16_t* buf = ensure_canvas(L, ctx);
    int x = static_cast<int>(luaL_checkinteger(L, 1));
    int y = static_cast<int>(luaL_checkinteger(L, 2));
    size_t len = 0;
    const char* text = luaL_checklstring(L, 3, &len);
    uint16_t c565 = parse_color_arg(L, 4, 0xFFFFFF);
    int scale = static_cast<int>(luaL_optinteger(L, 5, 2));
    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;
    const char* align_str = luaL_optstring(L, 6, "left");
    int align_mode = 0;
    if (strcmp(align_str, "center") == 0) align_mode = 1;
    else if (strcmp(align_str, "right") == 0) align_mode = 2;

    int line_step = 9 * scale;
    const char* p = text;
    const char* end = text + len;
    int cur_y = y;
    while (p < end) {
        const char* nl = static_cast<const char*>(memchr(p, '\n', static_cast<size_t>(end - p)));
        size_t seg_len = nl ? static_cast<size_t>(nl - p) : static_cast<size_t>(end - p);
        if (seg_len > 0 && p[seg_len - 1] == '\r') --seg_len;
        draw_text_line(buf, x, cur_y, p, seg_len, c565, scale, align_mode);
        if (!nl) break;
        p = nl + 1;
        cur_y += line_step;
    }
    return 0;
}

static int l_screen_present(lua_State* L) {
    LuaSdkContext* ctx = require_live_ctx(L, "pix.screen.present");
    uint16_t* buf = ensure_canvas(L, ctx);
    bool ok = ui_face_show_image_rgb565(buf, SCREEN_WIDTH, SCREEN_HEIGHT, UI_OVERLAY_CUSTOM_CANVAS);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

static int l_screen_hide(lua_State* L) {
    require_live_ctx(L, "pix.screen.hide");
    ui_face_hide_image();
    return 0;
}

}  // namespace

void lua_pix_push_cjson(lua_State* L, const cJSON* item, int depth) {
    if (!item || depth > MAX_JSON_DEPTH || cJSON_IsNull(item)) {
        lua_pushnil(L);
        return;
    }
    if (cJSON_IsBool(item)) {
        lua_pushboolean(L, cJSON_IsTrue(item) ? 1 : 0);
        return;
    }
    if (cJSON_IsNumber(item)) {
        double d = item->valuedouble;
        double intpart = 0.0;
        if (modf(d, &intpart) == 0.0 && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
            lua_pushinteger(L, static_cast<lua_Integer>(d));
        } else {
            lua_pushnumber(L, static_cast<lua_Number>(d));
        }
        return;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        lua_pushstring(L, item->valuestring);
        return;
    }
    if (cJSON_IsArray(item)) {
        lua_newtable(L);
        int idx = 1;
        for (const cJSON* child = item->child; child != nullptr; child = child->next) {
            lua_pix_push_cjson(L, child, depth + 1);
            lua_rawseti(L, -2, idx++);
        }
        return;
    }
    if (cJSON_IsObject(item)) {
        lua_newtable(L);
        for (const cJSON* child = item->child; child != nullptr; child = child->next) {
            if (child->string) {
                lua_pix_push_cjson(L, child, depth + 1);
                lua_setfield(L, -2, child->string);
            }
        }
        return;
    }
    lua_pushnil(L);
}

cJSON* lua_pix_to_cjson(lua_State* L, int idx, int depth) {
    if (depth > MAX_JSON_DEPTH) {
        return cJSON_CreateNull();
    }
    int abs_idx = lua_absindex(L, idx);
    int t = lua_type(L, abs_idx);
    switch (t) {
        case LUA_TNIL:
        case LUA_TNONE:
            return cJSON_CreateNull();
        case LUA_TBOOLEAN:
            return cJSON_CreateBool(lua_toboolean(L, abs_idx));
        case LUA_TNUMBER:
            return cJSON_CreateNumber(static_cast<double>(lua_tonumber(L, abs_idx)));
        case LUA_TSTRING:
            return cJSON_CreateString(lua_tostring(L, abs_idx));
        case LUA_TTABLE: {
            // Detect whether table is a 1..N contiguous array
            lua_Integer max_int = 0;
            size_t total_keys = 0;
            bool all_pos_ints = true;

            lua_pushnil(L);
            while (lua_next(L, abs_idx) != 0) {
                ++total_keys;
                if (lua_isinteger(L, -2)) {
                    lua_Integer k = lua_tointeger(L, -2);
                    if (k >= 1) {
                        if (k > max_int) max_int = k;
                    } else {
                        all_pos_ints = false;
                    }
                } else {
                    all_pos_ints = false;
                }
                lua_pop(L, 1);
            }

            if (total_keys > 0 && all_pos_ints && static_cast<size_t>(max_int) == total_keys) {
                cJSON* arr = cJSON_CreateArray();
                for (lua_Integer i = 1; i <= max_int; ++i) {
                    lua_rawgeti(L, abs_idx, i);
                    cJSON* elem = lua_pix_to_cjson(L, -1, depth + 1);
                    lua_pop(L, 1);
                    if (elem) cJSON_AddItemToArray(arr, elem);
                }
                return arr;
            }

            cJSON* obj = cJSON_CreateObject();
            lua_pushnil(L);
            while (lua_next(L, abs_idx) != 0) {
                String key_str;
                if (lua_type(L, -2) == LUA_TSTRING) {
                    key_str = String(lua_tostring(L, -2));
                } else if (lua_isinteger(L, -2)) {
                    key_str = String(static_cast<long>(lua_tointeger(L, -2)));
                }
                if (key_str.length() > 0) {
                    cJSON* child = lua_pix_to_cjson(L, -1, depth + 1);
                    if (child) cJSON_AddItemToObject(obj, key_str.c_str(), child);
                }
                lua_pop(L, 1);
            }
            return obj;
        }
        default:
            return cJSON_CreateNull();
    }
}

void lua_pix_sdk_register(lua_State* L, LuaSdkContext* ctx) {
    lua_pushlightuserdata(L, &kSdkCtxRegistryKey);
    lua_pushlightuserdata(L, ctx);
    lua_rawset(L, LUA_REGISTRYINDEX);

    lua_pushcfunction(L, l_safe_print);
    lua_setglobal(L, "print");

    lua_newtable(L);  // pix

    // pix.http
    static const luaL_Reg kHttpFuncs[] = {
        {"get", l_http_get},
        {"post", l_http_post},
        {"request", l_http_request},
        {"url_encode", l_http_url_encode},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kHttpFuncs);
    lua_setfield(L, -2, "http");

    // pix.json
    static const luaL_Reg kJsonFuncs[] = {
        {"encode", l_json_encode},
        {"decode", l_json_decode},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kJsonFuncs);
    lua_setfield(L, -2, "json");

    // pix.store
    static const luaL_Reg kStoreFuncs[] = {
        {"get", l_store_get},
        {"set", l_store_set},
        {"delete", l_store_delete},
        {"all", l_store_all},
        {"clear", l_store_clear},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kStoreFuncs);
    lua_setfield(L, -2, "store");

    // pix.fs
    static const luaL_Reg kFsFuncs[] = {
        {"read", l_fs_read},
        {"write", l_fs_write},
        {"exists", l_fs_exists},
        {"list", l_fs_list},
        {"remove", l_fs_remove},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kFsFuncs);
    lua_setfield(L, -2, "fs");

    // pix.config
    static const luaL_Reg kConfigFuncs[] = {
        {"get", l_config_get},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kConfigFuncs);
    lua_setfield(L, -2, "config");

    // pix.time
    static const luaL_Reg kTimeFuncs[] = {
        {"now", l_time_now},
        {"epoch", l_time_epoch},
        {"synced", l_time_synced},
        {"parts", l_time_parts},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kTimeFuncs);
    lua_setfield(L, -2, "time");

    // pix.device
    static const luaL_Reg kDeviceFuncs[] = {
        {"info", l_device_info},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kDeviceFuncs);
    lua_setfield(L, -2, "device");

    // pix.audio
    static const luaL_Reg kAudioFuncs[] = {
        {"beep", l_audio_beep},
        {"melody", l_audio_melody},
        {"set_volume", l_audio_set_volume},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kAudioFuncs);
    lua_setfield(L, -2, "audio");

    // pix.notes
    static const luaL_Reg kNotesFuncs[] = {
        {"list", l_notes_list},
        {"read", l_notes_read},
        {"write", l_notes_write},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kNotesFuncs);
    lua_setfield(L, -2, "notes");

    // pix.timers
    static const luaL_Reg kTimersFuncs[] = {
        {"add", l_timers_add},
        {"list", l_timers_list},
        {"remove", l_timers_remove},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kTimersFuncs);
    lua_setfield(L, -2, "timers");

    // pix.reminders
    static const luaL_Reg kRemindersFuncs[] = {
        {"add", l_reminders_add},
        {"list", l_reminders_list},
        {"remove", l_reminders_remove},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kRemindersFuncs);
    lua_setfield(L, -2, "reminders");

    // pix.notify
    lua_pushcfunction(L, l_pix_notify);
    lua_setfield(L, -2, "notify");

    // pix.screen
    static const luaL_Reg kScreenFuncs[] = {
        {"clear", l_screen_clear},
        {"pixel", l_screen_pixel},
        {"line", l_screen_line},
        {"rect", l_screen_rect},
        {"circle", l_screen_circle},
        {"progress", l_screen_progress},
        {"text", l_screen_text},
        {"present", l_screen_present},
        {"hide", l_screen_hide},
        {nullptr, nullptr}
    };
    luaL_newlib(L, kScreenFuncs);
    lua_pushinteger(L, SCREEN_WIDTH);
    lua_setfield(L, -2, "WIDTH");
    lua_pushinteger(L, SCREEN_HEIGHT);
    lua_setfield(L, -2, "HEIGHT");
    lua_setfield(L, -2, "screen");

    lua_setglobal(L, "pix");
}

void lua_pix_sdk_cleanup(LuaSdkContext& ctx) {
    if (ctx.canvas_buf != nullptr) {
        heap_caps_free(ctx.canvas_buf);
        ctx.canvas_buf = nullptr;
    }
}
