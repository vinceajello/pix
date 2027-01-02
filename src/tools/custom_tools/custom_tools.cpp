#include "custom_tools.h"

#include <SD_MMC.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "internals/ssd/ssd.h"
#include "libraries/http/http_client.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/tool_utils/tool_utils.h"
#include "libraries/webtime/webtime.h"
#include "lua_sandbox.h"
#include "tools/errors/errors.h"
#include "ui/face/ui_face.h"

namespace {

static const char* GEMINI_HOST = "generativelanguage.googleapis.com";
static const int MAX_DEV_ATTEMPTS = 3;  // Initial generation + up to 2 auto-repair retries

// Management & immediate-execution bridge tools
static const char* const kMgmtTools[] = {
    "list_custom_tools",
    "read_custom_tool",
    "delete_tool",
    "run_custom_tool",
    "create_tool",
    "edit_tool",
    nullptr
};

struct CustomToolMeta {
    String name;
    String description;
    String parameters_json;  // Normalized Gemini OBJECT schema JSON string
    int version = 1;
    String updated_at;
};

static String s_api_key = "";
static String s_dev_model = "";
static bool s_sd_ready = false;
static bool s_initialized = false;
static SemaphoreHandle_t s_ct_mutex = nullptr;
static std::vector<CustomToolMeta> s_tools;

static bool custom_tools_owns_tool(const char* fn_name);
static void custom_tools_append_prompt(String& full_instruction);

static const ToolSuiteEntry kCustomToolsSuite = {
    "custom_tools",
    nullptr,  // Dynamic ownership handled by custom_tools_owns_tool (gates create/edit on GEMINI_DEV_MODEL)
    nullptr,
    custom_tools_add_declarations,
    custom_tools_execute,
    UI_FACE_TOOL_CUSTOM,
    4000,
    nullptr,
    nullptr,
    custom_tools_owns_tool,
    custom_tools_append_prompt
};

static void ensure_mutex() {
    if (s_ct_mutex == nullptr) {
        s_ct_mutex = xSemaphoreCreateMutex();
    }
}

static String sanitize_tool_name(const String& raw) {
    String s = raw;
    s.trim();
    s.toLowerCase();

    String out;
    out.reserve(40);
    for (size_t i = 0; i < s.length() && out.length() < 40; ++i) {
        char c = s.charAt(i);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
            if (out.length() == 0 && (c >= '0' && c <= '9')) {
                out += 't';
            }
            out += c;
        } else if (c == '-' || c == ' ') {
            if (out.length() > 0 && out.charAt(out.length() - 1) != '_') {
                out += '_';
            }
        }
    }
    while (out.endsWith("_")) {
        out.remove(out.length() - 1);
    }
    return out;
}

static bool is_mgmt_tool_name(const char* fn_name) {
    if (!fn_name) return false;
    for (size_t i = 0; kMgmtTools[i] != nullptr; ++i) {
        if (strcmp(kMgmtTools[i], fn_name) == 0) return true;
    }
    return false;
}

static int find_tool_index_locked(const String& name) {
    for (size_t i = 0; i < s_tools.size(); ++i) {
        if (s_tools[i].name == name) return static_cast<int>(i);
    }
    return -1;
}

static bool custom_tools_owns_tool(const char* fn_name) {
    if (!fn_name || fn_name[0] == '\0') return false;

    if (strcmp(fn_name, "create_tool") == 0 || strcmp(fn_name, "edit_tool") == 0) {
        return custom_tools_dev_is_configured();
    }
    if (strcmp(fn_name, "list_custom_tools") == 0 ||
        strcmp(fn_name, "read_custom_tool") == 0 ||
        strcmp(fn_name, "delete_tool") == 0 ||
        strcmp(fn_name, "run_custom_tool") == 0) {
        return true;
    }

    ensure_mutex();
    bool found = false;
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    found = (find_tool_index_locked(String(fn_name)) >= 0);
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
    return found;
}

static void custom_tools_append_prompt(String& full_instruction) {
    full_instruction += "\nYou have custom tool utilities (list_custom_tools, read_custom_tool, delete_tool, run_custom_tool).";
    if (custom_tools_dev_is_configured()) {
        full_instruction += " When the user asks to create or change a tool, immediately call create_tool or edit_tool with a brief summary of what they want (do not write code or use googleSearch). "
                            "Right after create_tool or edit_tool succeeds, run it via run_custom_tool.";
    }

    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    if (!s_tools.empty()) {
        full_instruction += "\n[Installed Custom Tools (";
        full_instruction += String(static_cast<unsigned>(s_tools.size()));
        full_instruction += ")]: ";
        for (size_t i = 0; i < s_tools.size(); ++i) {
            if (i > 0) full_instruction += ", ";
            full_instruction += s_tools[i].name;
            full_instruction += " (";
            full_instruction += s_tools[i].description;
            full_instruction += ")";
        }
    }
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
}

/**
 * @brief Sanitize and normalize a JSON parameter schema into strict Gemini OpenAPI format
 *        (OBJECT with STRING/INTEGER/NUMBER/BOOLEAN properties) so invalid fields can
 *        never break Gemini Live WebSocket setup with code 1007.
 */
static bool normalize_gemini_parameters_schema(const cJSON* in_params, String& out_schema_json, String& out_err) {
    cJSON* norm = cJSON_CreateObject();
    cJSON_AddStringToObject(norm, "type", "OBJECT");
    cJSON* norm_props = cJSON_AddObjectToObject(norm, "properties");

    std::vector<String> valid_prop_names;

    if (in_params && cJSON_IsObject(in_params)) {
        const cJSON* props = cJSON_GetObjectItemCaseSensitive(in_params, "properties");
        if (props && cJSON_IsObject(props)) {
            for (const cJSON* prop = props->child; prop != nullptr; prop = prop->next) {
                if (!prop->string || prop->string[0] == '\0' || !cJSON_IsObject(prop)) continue;

                String pname = sanitize_tool_name(String(prop->string));
                if (pname.length() == 0) continue;

                String ptype = tool_get_json_string(const_cast<cJSON*>(prop), "type", "STRING");
                ptype.trim();
                ptype.toUpperCase();
                if (ptype == "INT") ptype = "INTEGER";
                else if (ptype == "FLOAT" || ptype == "DOUBLE") ptype = "NUMBER";
                else if (ptype == "BOOL") ptype = "BOOLEAN";

                if (ptype != "STRING" && ptype != "INTEGER" && ptype != "NUMBER" && ptype != "BOOLEAN") {
                    ptype = "STRING";
                }

                String pdesc = tool_get_json_string(const_cast<cJSON*>(prop), "description", "");
                pdesc.trim();

                cJSON* p_out = cJSON_AddObjectToObject(norm_props, pname.c_str());
                cJSON_AddStringToObject(p_out, "type", ptype.c_str());
                if (pdesc.length() > 0) {
                    cJSON_AddStringToObject(p_out, "description", pdesc.c_str());
                }

                if (ptype == "STRING") {
                    const cJSON* enum_arr = cJSON_GetObjectItemCaseSensitive(prop, "enum");
                    if (enum_arr && cJSON_IsArray(enum_arr) && cJSON_GetArraySize(enum_arr) > 0) {
                        cJSON* e_out = cJSON_AddArrayToObject(p_out, "enum");
                        int en = cJSON_GetArraySize(enum_arr);
                        for (int k = 0; k < en && k < 16; ++k) {
                            const cJSON* ev = cJSON_GetArrayItem(enum_arr, k);
                            if (ev && cJSON_IsString(ev) && ev->valuestring) {
                                cJSON_AddItemToArray(e_out, cJSON_CreateString(ev->valuestring));
                            }
                        }
                    }
                }

                valid_prop_names.push_back(pname);
            }
        }

        const cJSON* req = cJSON_GetObjectItemCaseSensitive(in_params, "required");
        if (req && cJSON_IsArray(req) && !valid_prop_names.empty()) {
            cJSON* req_out = nullptr;
            int rn = cJSON_GetArraySize(req);
            for (int i = 0; i < rn; ++i) {
                const cJSON* ritem = cJSON_GetArrayItem(req, i);
                if (!ritem || !cJSON_IsString(ritem) || !ritem->valuestring) continue;
                String rname = sanitize_tool_name(String(ritem->valuestring));
                bool exists = false;
                for (const auto& vp : valid_prop_names) {
                    if (vp == rname) {
                        exists = true;
                        break;
                    }
                }
                if (exists) {
                    if (!req_out) req_out = cJSON_AddArrayToObject(norm, "required");
                    cJSON_AddItemToArray(req_out, cJSON_CreateString(rname.c_str()));
                }
            }
        }
    }

    char* printed = cJSON_PrintUnformatted(norm);
    cJSON_Delete(norm);
    if (!printed) {
        out_err = "Out of memory normalizing tool parameters schema.";
        return false;
    }
    out_schema_json = String(printed);
    cJSON_free(printed);
    return true;
}

static bool read_sd_text_file(const String& path, String& out_text, size_t max_bytes = 65536) {
    out_text = "";
    if (!SD_MMC.exists(path.c_str())) return false;
    File f = SD_MMC.open(path.c_str(), FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        return false;
    }
    size_t sz = f.size();
    if (sz > max_bytes) {
        f.close();
        return false;
    }
    out_text.reserve(sz + 1);
    while (f.available()) {
        out_text += static_cast<char>(f.read());
    }
    f.close();
    return true;
}

static bool write_sd_text_file(const String& path, const String& content) {
    File f = SD_MMC.open(path.c_str(), FILE_WRITE);
    if (!f) return false;
    size_t len = content.length();
    size_t w = (len > 0) ? f.write(reinterpret_cast<const uint8_t*>(content.c_str()), len) : 0;
    f.flush();
    f.close();
    return (w == len);
}

static bool load_single_tool_dir_locked(const String& tool_dir_name) {
    String clean = sanitize_tool_name(tool_dir_name);
    if (clean.length() < 2 || clean != tool_dir_name) return false;
    if (is_mgmt_tool_name(clean.c_str()) || tool_registry_is_reserved_name(clean.c_str(), "custom_tools")) {
        return false;
    }

    String base = String(CUSTOM_TOOLS_DIR_PATH) + "/" + clean;
    String manifest_path = base + "/manifest.json";
    String lua_path = base + "/tool.lua";
    if (!SD_MMC.exists(manifest_path.c_str()) || !SD_MMC.exists(lua_path.c_str())) {
        return false;
    }

    String manifest_text;
    if (!read_sd_text_file(manifest_path, manifest_text, 16384)) {
        return false;
    }

    cJSON* doc = cJSON_Parse(manifest_text.c_str());
    if (!doc || !cJSON_IsObject(doc)) {
        if (doc) cJSON_Delete(doc);
        return false;
    }

    String desc = tool_get_json_string(doc, "description", "");
    desc.trim();
    if (desc.length() == 0) desc = "Custom Lua tool " + clean;

    const cJSON* params = cJSON_GetObjectItemCaseSensitive(doc, "parameters");
    String norm_params, norm_err;
    if (!normalize_gemini_parameters_schema(params, norm_params, norm_err)) {
        cJSON_Delete(doc);
        return false;
    }

    CustomToolMeta meta;
    meta.name = clean;
    meta.description = desc;
    meta.parameters_json = norm_params;
    meta.version = tool_get_json_int(doc, "version", 1);
    meta.updated_at = tool_get_json_string(doc, "updated_at", "");
    cJSON_Delete(doc);

    int existing = find_tool_index_locked(clean);
    if (existing >= 0) {
        s_tools[static_cast<size_t>(existing)] = meta;
    } else if (s_tools.size() < CUSTOM_TOOLS_MAX_COUNT) {
        s_tools.push_back(meta);
    } else {
        return false;
    }
    return true;
}

static void scan_all_custom_tools_locked() {
    s_tools.clear();
    if (!s_sd_ready || !SD_MMC.exists(CUSTOM_TOOLS_DIR_PATH)) return;

    File root = SD_MMC.open(CUSTOM_TOOLS_DIR_PATH);
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        return;
    }

    std::vector<String> dir_names;
    File entry = root.openNextFile();
    while (entry) {
        if (entry.isDirectory()) {
            String dname = String(entry.name());
            int slash = dname.lastIndexOf('/');
            if (slash >= 0) dname = dname.substring(slash + 1);
            if (!dname.startsWith(".")) {
                dir_names.push_back(dname);
            }
        }
        entry.close();
        entry = root.openNextFile();
    }
    root.close();

    std::sort(dir_names.begin(), dir_names.end());
    for (const auto& d : dir_names) {
        if (s_tools.size() >= CUSTOM_TOOLS_MAX_COUNT) break;
        load_single_tool_dir_locked(d);
    }
}

static bool save_tool_to_sd_locked(const CustomToolMeta& meta, const String& lua_code, String& out_err) {
    if (!s_sd_ready) {
        out_err = "MicroSD card is not mounted.";
        return false;
    }
    if (!SD_MMC.exists(CUSTOM_TOOLS_DIR_PATH) && !SD_MMC.mkdir(CUSTOM_TOOLS_DIR_PATH)) {
        out_err = "Failed to create /custom_tools directory on SD.";
        return false;
    }
    String dir = String(CUSTOM_TOOLS_DIR_PATH) + "/" + meta.name;
    if (!SD_MMC.exists(dir.c_str()) && !SD_MMC.mkdir(dir.c_str())) {
        out_err = "Failed to create directory " + dir;
        return false;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", meta.name.c_str());
    cJSON_AddStringToObject(root, "description", meta.description.c_str());
    cJSON* params_obj = cJSON_Parse(meta.parameters_json.c_str());
    if (!params_obj) params_obj = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "parameters", params_obj);
    cJSON_AddNumberToObject(root, "version", meta.version);
    cJSON_AddStringToObject(root, "updated_at", meta.updated_at.c_str());

    char* manifest_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!manifest_str) {
        out_err = "Failed to serialize manifest.json.";
        return false;
    }
    String manifest_content(manifest_str);
    cJSON_free(manifest_str);

    if (!write_sd_text_file(dir + "/manifest.json", manifest_content)) {
        out_err = "Failed writing " + dir + "/manifest.json to SD.";
        return false;
    }
    if (!write_sd_text_file(dir + "/tool.lua", lua_code)) {
        out_err = "Failed writing " + dir + "/tool.lua to SD.";
        return false;
    }

    int idx = find_tool_index_locked(meta.name);
    if (idx >= 0) {
        s_tools[static_cast<size_t>(idx)] = meta;
    } else {
        s_tools.push_back(meta);
    }
    return true;
}

static bool remove_directory_recursive(const String& dir_path) {
    File dir = SD_MMC.open(dir_path.c_str());
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return false;
    }

    std::vector<String> files;
    std::vector<String> subdirs;
    File entry = dir.openNextFile();
    while (entry) {
        String ename = String(entry.name());
        int slash = ename.lastIndexOf('/');
        if (slash >= 0) ename = ename.substring(slash + 1);
        String full = dir_path + "/" + ename;
        if (entry.isDirectory()) {
            subdirs.push_back(full);
        } else {
            files.push_back(full);
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    for (const auto& sd : subdirs) remove_directory_recursive(sd);
    for (const auto& fp : files) SD_MMC.remove(fp.c_str());
    return SD_MMC.rmdir(dir_path.c_str());
}

// ============================================================================
// GEMINI_DEV_MODEL System Specification & Self-Repair Pipeline
// ============================================================================

static const char* kDevSystemSpec =
    "You are Pix's embedded Lua 5.4 tool developer targeting an ESP32-S3 with a 368x448 AMOLED screen.\n"
    "Respond ONLY with a single JSON object matching this exact structure (no markdown fences):\n"
    "{\n"
    "  \"manifest\": {\n"
    "    \"name\": \"snake_case_tool_name\",\n"
    "    \"description\": \"Clear description of when and how the voice assistant should call this tool.\",\n"
    "    \"parameters\": {\n"
    "      \"type\": \"OBJECT\",\n"
    "      \"properties\": {\n"
    "        \"arg_name\": { \"type\": \"STRING\", \"description\": \"...\" }\n"
    "      },\n"
    "      \"required\": [\"arg_name\"]\n"
    "    }\n"
    "  },\n"
    "  \"lua_code\": \"function execute(args)\\n  -- Lua 5.4 implementation\\n  return 'result'\\nend\"\n"
    "}\n\n"
    "STRICT RULES:\n"
    "1. Parameter property types MUST be one of: STRING, INTEGER, NUMBER, BOOLEAN (all uppercase). Make args simple flat fields.\n"
    "2. `lua_code` MUST be valid Lua 5.4 defining global `function execute(args)` where `args` is a Lua table of the input parameters.\n"
    "3. NEVER call network, file, store, audio, or screen functions at top-level outside `execute(args)` (top-level is dry-run validated with side effects blocked!).\n"
    "4. Only standard `base` (no dofile/loadfile), `string`, `table`, `math`, `utf8`, and the `pix` global SDK exist (`io`, `os`, `require` do NOT exist).\n"
    "5. Execution limits: 512 KB RAM, 15s wall-clock timeout. Return a concise spoken-friendly string (or small summary table) from `execute(args)`, and handle HTTP/API failures cleanly with `if not res.ok then return 'Error: ...' end`.\n\n"
    "AVAILABLE `pix` HOST SDK:\n"
    "- `pix.http.get(url, headers_tbl?)` -> `{ok=bool, status=int, body=str, error=str?}` (supports https:// and http://)\n"
    "- `pix.http.post(url, body_str, content_type?, headers_tbl?)` -> `{ok, status, body, error}`\n"
    "- `pix.http.request({url=..., method='GET'|'POST'|'PUT'|'PATCH'|'DELETE', headers={...}, body=..., content_type=..., timeout_ms=...})` -> `{ok, status, body, error}`\n"
    "- `pix.http.url_encode(str)` -> encoded_str\n"
    "- `pix.json.decode(json_str)` -> `value, err_str`; `pix.json.encode(lua_val)` -> `json_str`\n"
    "- `pix.store.get(key, default?)`, `pix.store.set(key, val)`, `pix.store.delete(key)`, `pix.store.all()`, `pix.store.clear()` (persistent per-tool KV JSON store across reboots)\n"
    "- `pix.fs.read(path)` -> `str, err`; `pix.fs.write(path, str, append?)` -> `bool, err`; `pix.fs.exists(path)` -> `bool`; `pix.fs.list(dir?)` -> `array`; `pix.fs.remove(path)` -> `bool` (paths in `/custom_data/...`)\n"
    "- `pix.config.get(key, default?)` -> `str|nil` (reads user custom API keys from `/setup/setup.txt`)\n"
    "- `pix.time.now(strftime_fmt?)` -> `str`; `pix.time.epoch()` -> `int`; `pix.time.synced()` -> `bool`; `pix.time.parts()` -> `{year,month,day,hour,min,sec,wday}`\n"
    "- `pix.device.info()` -> `{screen_width=368, screen_height=448, battery_percent, battery_mv, charging, usb_plugged, wifi_connected, wifi_rssi, ip, free_heap, free_psram, uptime_ms}`\n"
    "- `pix.audio.beep(freq_hz, duration_ms)`, `pix.audio.melody({{freq, ms}, ...})`, `pix.audio.set_volume(0..100)`\n"
    "- `pix.notes.list()`, `pix.notes.read(name)`, `pix.notes.write(name, text, append?)`\n"
    "- `pix.timers.add(name, duration_seconds)`, `pix.timers.list()`, `pix.timers.remove(id)`\n"
    "- `pix.reminders.add(name, text, 'YYYY-MM-DD HH:MM:SS')`, `pix.reminders.list()`, `pix.reminders.remove(id)`\n"
    "- `pix.notify(title, message)` -> creates a persistent notification & lights the screen notification dot\n"
    "- `pix.screen` (368x448 AMOLED RGB565 canvas; colors accept `0xRRGGBB` int or `'#RRGGBB'` string; 5x7 font where each char is `6*scale` px wide by `8*scale` px tall):\n"
    "  `pix.screen.WIDTH` (368), `pix.screen.HEIGHT` (448),\n"
    "  `pix.screen.clear(color?)`, `pix.screen.pixel(x, y, color)`, `pix.screen.line(x1, y1, x2, y2, color, thickness?)`,\n"
    "  `pix.screen.rect(x, y, w, h, color, filled?, radius?)`, `pix.screen.circle(cx, cy, r, color, filled?)`,\n"
    "  `pix.screen.progress(x, y, w, h, ratio_0_to_1, fg_color?, bg_color?)`,\n"
    "  `pix.screen.text(x, y, str, color?, scale_1_to_6?, 'left'|'center'|'right')`,\n"
    "  `pix.screen.present()` (MUST call at the end of drawing to show the card on screen; keep safe ~24px margins for rounded display corners), `pix.screen.hide()`.\n";

static String strip_markdown_json_fence(const String& raw) {
    String s = raw;
    s.trim();
    if (s.startsWith("```")) {
        int nl = s.indexOf('\n');
        if (nl >= 0) {
            s = s.substring(nl + 1);
        }
        int end_fence = s.lastIndexOf("```");
        if (end_fence >= 0) {
            s = s.substring(0, end_fence);
        }
        s.trim();
    }
    return s;
}

static bool call_dev_model(const String& user_prompt, int& out_http_code, String& out_model_json, String& out_err) {
    out_http_code = -1;
    out_model_json = "";
    out_err = "";

    if (!custom_tools_dev_is_configured()) {
        out_err = "GEMINI_DEV_MODEL is not configured in /setup/setup.txt.";
        return false;
    }

    cJSON* req = cJSON_CreateObject();
    cJSON* sys = cJSON_AddObjectToObject(req, "systemInstruction");
    cJSON* sys_parts = cJSON_AddArrayToObject(sys, "parts");
    cJSON* sys_p0 = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_p0, "text", kDevSystemSpec);
    cJSON_AddItemToArray(sys_parts, sys_p0);

    cJSON* contents = cJSON_AddArrayToObject(req, "contents");
    cJSON* turn = cJSON_CreateObject();
    cJSON_AddStringToObject(turn, "role", "user");
    cJSON* parts = cJSON_AddArrayToObject(turn, "parts");
    cJSON* p0 = cJSON_CreateObject();
    cJSON_AddStringToObject(p0, "text", user_prompt.c_str());
    cJSON_AddItemToArray(parts, p0);
    cJSON_AddItemToArray(contents, turn);

    cJSON* gen_cfg = cJSON_AddObjectToObject(req, "generationConfig");
    cJSON_AddStringToObject(gen_cfg, "responseMimeType", "application/json");
    cJSON_AddNumberToObject(gen_cfg, "temperature", 0.2);

    char* body_cstr = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body_cstr) {
        out_err = "Failed to serialize GEMINI_DEV_MODEL request JSON.";
        return false;
    }
    String body(body_cstr);
    cJSON_free(body_cstr);

    HttpRequestOptions opts;
    opts.method = "POST";
    opts.host = GEMINI_HOST;
    opts.path = "/v1beta/models/" + s_dev_model + ":generateContent?key=" + s_api_key;
    opts.content_type = "application/json";
    opts.connect_timeout_ms = 15000;
    opts.read_timeout_ms = 45000;
    opts.log_tag = "CustomDev";

    String resp;
    bool ok = http_request(opts, body, out_http_code, resp, 96 * 1024);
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
        out_err = (out_http_code > 0) ? ("HTTP " + String(out_http_code) + ": " + resp.substring(0, 240)) : resp;
        return false;
    }

    cJSON* doc = cJSON_Parse(resp.c_str());
    if (!doc) {
        out_err = "Failed to parse GEMINI_DEV_MODEL HTTP response JSON.";
        return false;
    }

    cJSON* cands = cJSON_GetObjectItem(doc, "candidates");
    cJSON* cand0 = (cands && cJSON_IsArray(cands)) ? cJSON_GetArrayItem(cands, 0) : nullptr;
    cJSON* content = cand0 ? cJSON_GetObjectItem(cand0, "content") : nullptr;
    cJSON* rparts = content ? cJSON_GetObjectItem(content, "parts") : nullptr;

    String extracted;
    if (rparts && cJSON_IsArray(rparts)) {
        int n = cJSON_GetArraySize(rparts);
        for (int i = 0; i < n; ++i) {
            cJSON* part = cJSON_GetArrayItem(rparts, i);
            if (!part) continue;
            // Skip internal reasoning parts on thinking models
            cJSON* thought = cJSON_GetObjectItem(part, "thought");
            if (thought && cJSON_IsTrue(thought)) continue;
            cJSON* txt = cJSON_GetObjectItem(part, "text");
            if (txt && cJSON_IsString(txt) && txt->valuestring) {
                extracted = String(txt->valuestring);
            }
        }
    }
    cJSON_Delete(doc);

    extracted = strip_markdown_json_fence(extracted);
    if (extracted.length() == 0) {
        out_err = "GEMINI_DEV_MODEL returned empty tool output.";
        return false;
    }
    out_model_json = extracted;
    return true;
}

static bool parse_and_validate_candidate(const String& candidate_json,
                                         const String& forced_name,
                                         bool is_edit,
                                         CustomToolMeta& out_meta,
                                         String& out_lua_code,
                                         String& out_diag_err) {
    out_diag_err = "";
    cJSON* root = cJSON_Parse(candidate_json.c_str());
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        out_diag_err = "Model response was not a valid JSON object.";
        return false;
    }

    cJSON* manifest = cJSON_GetObjectItemCaseSensitive(root, "manifest");
    if (!manifest || !cJSON_IsObject(manifest)) {
        cJSON_Delete(root);
        out_diag_err = "Missing 'manifest' object in response JSON.";
        return false;
    }

    String code = tool_get_json_string(root, "lua_code", "");
    code.trim();
    if (code.length() == 0) {
        cJSON_Delete(root);
        out_diag_err = "Missing or empty 'lua_code' string in response JSON.";
        return false;
    }

    String raw_name = (forced_name.length() > 0) ? forced_name : tool_get_json_string(manifest, "name", "");
    String clean_name = sanitize_tool_name(raw_name);
    if (clean_name.length() < 2) {
        cJSON_Delete(root);
        out_diag_err = "Invalid tool name '" + raw_name + "' (use snake_case letters/digits, at least 2 chars).";
        return false;
    }
    if (is_mgmt_tool_name(clean_name.c_str()) || tool_registry_is_reserved_name(clean_name.c_str(), "custom_tools")) {
        cJSON_Delete(root);
        out_diag_err = "Tool name '" + clean_name + "' collides with a built-in Pix tool; choose a different name.";
        return false;
    }

    String desc = tool_get_json_string(manifest, "description", "");
    desc.trim();
    if (desc.length() == 0) {
        cJSON_Delete(root);
        out_diag_err = "Missing 'manifest.description'.";
        return false;
    }

    const cJSON* params = cJSON_GetObjectItemCaseSensitive(manifest, "parameters");
    String norm_params;
    if (!normalize_gemini_parameters_schema(params, norm_params, out_diag_err)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON_Delete(root);

    String lua_err;
    if (!lua_sandbox_validate(code, lua_err)) {
        out_diag_err = lua_err;
        return false;
    }

    out_meta.name = clean_name;
    out_meta.description = desc;
    out_meta.parameters_json = norm_params;
    out_meta.updated_at = webtime_is_synced() ? webtime_get_formatted("%Y-%m-%d %H:%M:%S")
                                              : ("uptime+" + String(millis()) + "ms");
    out_lua_code = code;
    (void)is_edit;
    return true;
}

static String develop_and_persist_tool(const String& target_name,
                                       const String& initial_prompt,
                                       bool is_edit,
                                       int prev_version) {
    // Extend wrench icon on face during codegen + validation
    ui_face_set_tool_icon(UI_FACE_TOOL_CUSTOM, 45000);

    String prompt = initial_prompt;
    String last_candidate;
    String last_error;
    int last_http_code = 0;

    for (int attempt = 1; attempt <= MAX_DEV_ATTEMPTS; ++attempt) {
        PIX_LOGF("[CustomTools] %s '%s' via %s (attempt %d/%d)\n",
                 is_edit ? "Editing" : "Creating",
                 target_name.c_str(),
                 s_dev_model.c_str(),
                 attempt,
                 MAX_DEV_ATTEMPTS);

        int http_code = -1;
        String model_json;
        String api_err;
        if (!call_dev_model(prompt, http_code, model_json, api_err)) {
            last_http_code = http_code;
            last_error = "GEMINI_DEV_MODEL request failed: " + api_err;
            // Transport/auth 4xx errors won't recover by sending a code-repair prompt
            break;
        }

        last_candidate = model_json;
        CustomToolMeta meta;
        String lua_code;
        String val_err;
        String forced = is_edit ? target_name : sanitize_tool_name(target_name);
        if (parse_and_validate_candidate(model_json, forced, is_edit, meta, lua_code, val_err)) {
            meta.version = is_edit ? (prev_version + 1) : 1;

            ensure_mutex();
            if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
            if (!is_edit && find_tool_index_locked(meta.name) < 0 && s_tools.size() >= CUSTOM_TOOLS_MAX_COUNT) {
                if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
                return "Error: maximum of " + String(CUSTOM_TOOLS_MAX_COUNT) + " custom tools reached; delete an unused tool first.";
            }
            if (!is_edit) {
                int existing = find_tool_index_locked(meta.name);
                if (existing >= 0) {
                    meta.version = s_tools[static_cast<size_t>(existing)].version + 1;
                }
            }
            String sd_err;
            bool saved = save_tool_to_sd_locked(meta, lua_code, sd_err);
            if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);

            if (!saved) {
                PIX_REPORT_ERROR("CustomTools", 0, "Failed saving validated custom tool to microSD", sd_err);
                return "Error: " + sd_err;
            }

            PIX_LOGF("[CustomTools] Saved %s v%d (%u bytes Lua, attempt %d)\n",
                     meta.name.c_str(), meta.version, static_cast<unsigned>(lua_code.length()), attempt);
            return String(is_edit ? "Custom tool updated: " : "Custom tool created: ") + meta.name +
                   " (v" + String(meta.version) + ")\nDescription: " + meta.description +
                   "\nParameters schema: " + meta.parameters_json +
                   "\nReady now! Call run_custom_tool(name='" + meta.name + "', args_json='...') to execute it immediately in this session.";
        }

        last_error = val_err;
        PIX_LOGF("[CustomTools] Validation failed on attempt %d/%d: %s\n", attempt, MAX_DEV_ATTEMPTS, val_err.c_str());

        if (attempt < MAX_DEV_ATTEMPTS) {
            prompt = initial_prompt +
                     "\n\n--- PREVIOUS ATTEMPT FAILED ON-DEVICE VALIDATION ---\n"
                     "Validation Error:\n" + val_err +
                     "\n\nPrevious JSON Output:\n" + last_candidate +
                     "\n\nFix the error and return the corrected complete JSON object ({manifest, lua_code}).";
        }
    }

    PIX_REPORT_ERROR("CustomTools",
                     last_http_code,
                     String("Failed to ") + (is_edit ? "edit" : "create") + " custom tool '" + target_name + "'",
                     last_error);
    return "Error: failed to " + String(is_edit ? "edit" : "create") + " tool '" + target_name + "': " + last_error;
}

// ============================================================================
// Tool Operations (CRUD + Execution)
// ============================================================================

static String op_list_custom_tools() {
    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    if (s_tools.empty()) {
        if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
        return "(No custom tools installed)";
    }

    String out = "Installed custom tools (" + String(static_cast<unsigned>(s_tools.size())) + "):\n";
    for (size_t i = 0; i < s_tools.size(); ++i) {
        const auto& t = s_tools[i];
        out += String(static_cast<unsigned>(i + 1)) + ". " + t.name + " (v" + String(t.version) + "): " +
               t.description + "\n   Schema: " + t.parameters_json + "\n";
    }
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
    return out;
}

static String op_read_custom_tool(const String& raw_name) {
    String clean = sanitize_tool_name(raw_name);
    if (clean.length() == 0) return "Error: missing tool 'name'.";

    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    int idx = find_tool_index_locked(clean);
    if (idx < 0) {
        if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
        return "Custom tool '" + clean + "' not found.";
    }
    CustomToolMeta meta = s_tools[static_cast<size_t>(idx)];
    String lua_code;
    bool ok = read_sd_text_file(String(CUSTOM_TOOLS_DIR_PATH) + "/" + clean + "/tool.lua", lua_code, 32768);
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);

    if (!ok) {
        PIX_REPORT_ERROR("CustomTools", 0, "Failed reading custom tool script from SD card", clean);
        return "Error: failed reading tool.lua for '" + clean + "'.";
    }

    String out = "Tool: " + meta.name + " (v" + String(meta.version) + ", updated " + meta.updated_at + ")\n";
    out += "Description: " + meta.description + "\n";
    out += "Parameters: " + meta.parameters_json + "\n";
    out += "--- tool.lua ---\n" + lua_code;
    return out;
}

static String op_delete_tool(const String& raw_name) {
    String clean = sanitize_tool_name(raw_name);
    if (clean.length() == 0) return "Error: missing tool 'name'.";

    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    int idx = find_tool_index_locked(clean);
    if (idx < 0) {
        if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
        return "Custom tool '" + clean + "' not found.";
    }

    String dir = String(CUSTOM_TOOLS_DIR_PATH) + "/" + clean;
    bool removed = remove_directory_recursive(dir);
    if (removed) {
        s_tools.erase(s_tools.begin() + idx);
    }
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);

    if (!removed) {
        PIX_REPORT_ERROR("CustomTools", 0, "Failed deleting custom tool directory on SD card", dir);
        return "Error: failed to remove " + dir + " from SD card.";
    }

    PIX_LOGF("[CustomTools] Deleted custom tool '%s'\n", clean.c_str());
    return "Custom tool '" + clean + "' deleted.";
}

static String op_run_custom_tool(const String& raw_name, const cJSON* args_obj) {
    String clean = sanitize_tool_name(raw_name);
    if (clean.length() == 0) return "Error: missing custom tool name.";

    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    int idx = find_tool_index_locked(clean);
    if (idx < 0) {
        if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
        return "Error: custom tool '" + clean + "' is not installed.";
    }
    String lua_path = String(CUSTOM_TOOLS_DIR_PATH) + "/" + clean + "/tool.lua";
    String lua_code;
    bool read_ok = read_sd_text_file(lua_path, lua_code, 49152);
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);

    if (!read_ok) {
        PIX_REPORT_ERROR("CustomTool", 0, "Failed to read custom tool script from SD card", lua_path);
        return "Error: could not read " + lua_path;
    }

    String result, traceback;
    if (!lua_sandbox_execute(clean, lua_code, args_obj, result, traceback)) {
        PIX_REPORT_ERROR("CustomTool", 0, "Custom tool '" + clean + "' threw a runtime Lua error", traceback);
        return "Error executing custom tool '" + clean + "': " + traceback;
    }
    return result;
}

static String op_create_tool(cJSON* args) {
    if (!custom_tools_dev_is_configured()) {
        PIX_REPORT_ERROR("CustomTools", 0, "create_tool called without GEMINI_DEV_MODEL configured", "Set GEMINI_DEV_MODEL in /setup/setup.txt");
        return "Error: GEMINI_DEV_MODEL is not configured in /setup/setup.txt.";
    }

    String name = sanitize_tool_name(tool_get_json_string(args, "name"));
    String goal = tool_get_json_string(args, "goal");
    String desc = tool_get_json_string(args, "description");
    String reqs = tool_get_json_string(args, "requirements");
    String params_hint = tool_get_json_string(args, "parameters_hint");
    goal.trim();
    desc.trim();
    reqs.trim();
    params_hint.trim();

    if (name.length() < 2) {
        return "Error: provide a valid snake_case 'name' (at least 2 characters).";
    }
    if (goal.length() == 0 && desc.length() == 0 && reqs.length() == 0) {
        return "Error: provide 'goal' describing what the tool should do.";
    }
    if (is_mgmt_tool_name(name.c_str()) || tool_registry_is_reserved_name(name.c_str(), "custom_tools")) {
        return "Error: tool name '" + name + "' is reserved by a built-in Pix tool; pick another name.";
    }

    String prompt = "TASK: Create a new custom Lua 5.4 tool for Pix.\n";
    prompt += "Requested Tool Name: " + name + "\n";
    if (goal.length() > 0) prompt += "User Goal: " + goal + "\n";
    if (desc.length() > 0) prompt += "Tool Summary / Description: " + desc + "\n";
    if (reqs.length() > 0) prompt += "Detailed Functional Requirements:\n" + reqs + "\n";
    if (params_hint.length() > 0) prompt += "Expected Input Parameters Hint:\n" + params_hint + "\n";

    return develop_and_persist_tool(name, prompt, false, 0);
}

static String op_edit_tool(cJSON* args) {
    if (!custom_tools_dev_is_configured()) {
        PIX_REPORT_ERROR("CustomTools", 0, "edit_tool called without GEMINI_DEV_MODEL configured", "Set GEMINI_DEV_MODEL in /setup/setup.txt");
        return "Error: GEMINI_DEV_MODEL is not configured in /setup/setup.txt.";
    }

    String name = sanitize_tool_name(tool_get_json_string(args, "name"));
    String instructions = tool_get_json_string(args, "instructions");
    instructions.trim();

    if (name.length() == 0) return "Error: 'name' of the custom tool to edit is required.";
    if (instructions.length() == 0) return "Error: 'instructions' describing what to change or fix are required.";

    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    int idx = find_tool_index_locked(name);
    if (idx < 0) {
        if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
        return "Error: custom tool '" + name + "' not found.";
    }
    CustomToolMeta existing = s_tools[static_cast<size_t>(idx)];
    String current_lua;
    bool read_ok = read_sd_text_file(String(CUSTOM_TOOLS_DIR_PATH) + "/" + name + "/tool.lua", current_lua, 49152);
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);

    if (!read_ok) {
        PIX_REPORT_ERROR("CustomTools", 0, "Failed reading existing tool.lua for edit_tool", name);
        return "Error: could not read existing tool.lua for '" + name + "'.";
    }

    String prompt = "TASK: Edit and improve/fix the existing custom Lua 5.4 tool '" + name + "'.\n";
    prompt += "Keep manifest.name equal to '" + name + "'.\n";
    prompt += "Edit / Fix Instructions:\n" + instructions + "\n\n";
    prompt += "Current manifest.description: " + existing.description + "\n";
    prompt += "Current manifest.parameters: " + existing.parameters_json + "\n";
    prompt += "Current tool.lua:\n" + current_lua + "\n";

    // Attach recent error summary if relevant to help GEMINI_DEV_MODEL pinpoint runtime bugs
    if (errors_count() > 0) {
        String recent_errs = read_error("");
        if (recent_errs.indexOf(name) >= 0 || recent_errs.indexOf("CustomTool") >= 0) {
            prompt += "\nRecent Recorded Device Errors:\n" + recent_errs + "\n";
        }
    }

    return develop_and_persist_tool(name, prompt, true, existing.version);
}

}  // namespace

bool custom_tools_init(const String& api_key, const String& dev_model) {
    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);

    s_api_key = api_key;
    s_api_key.trim();
    s_dev_model = dev_model;
    s_dev_model.trim();
    if (s_dev_model.startsWith("models/")) {
        s_dev_model.remove(0, 7);
    }

    s_sd_ready = ssd_init();
    if (s_sd_ready) {
        if (!SD_MMC.exists(CUSTOM_TOOLS_DIR_PATH)) {
            s_sd_ready = SD_MMC.mkdir(CUSTOM_TOOLS_DIR_PATH);
        }
        if (s_sd_ready && !SD_MMC.exists(CUSTOM_DATA_DIR_PATH)) {
            SD_MMC.mkdir(CUSTOM_DATA_DIR_PATH);
        }
    }

    scan_all_custom_tools_locked();
    size_t loaded_n = s_tools.size();
    bool sd_ok = s_sd_ready;
    s_initialized = true;

    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);

    tool_registry_register(kCustomToolsSuite);
    PIX_LOGF("[CustomTools] Initialized (sd=%s, loaded=%u, dev_model=%s)\n",
             sd_ok ? "OK" : "NO_SD",
             static_cast<unsigned>(loaded_n),
             s_dev_model.length() > 0 ? s_dev_model.c_str() : "disabled");
    return sd_ok;
}

bool custom_tools_dev_is_configured() {
    return (s_api_key.length() > 0) && (s_dev_model.length() > 0);
}

size_t custom_tools_count() {
    ensure_mutex();
    size_t n = 0;
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    n = s_tools.size();
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
    return n;
}

void custom_tools_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;
    if (!s_initialized) return;

    cJSON* decls = tool_get_or_create_function_declarations(setup_obj);

    // 1. list_custom_tools
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "list_custom_tools");
        cJSON_AddStringToObject(fn, "description", "List all custom Lua tools installed in /custom_tools/ with their descriptions and argument schemas.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }

    // 2. read_custom_tool
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_custom_tool");
        cJSON_AddStringToObject(fn, "description", "Inspect a custom tool's manifest, parameters schema, and Lua source code by name.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");
        cJSON* p_name = cJSON_AddObjectToObject(props, "name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "The snake_case custom tool name.");
        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("name"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 3. delete_tool
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "delete_tool");
        cJSON_AddStringToObject(fn, "description", "Permanently delete an installed custom tool from /custom_tools/ by name.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");
        cJSON* p_name = cJSON_AddObjectToObject(props, "name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "The snake_case custom tool name to delete.");
        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("name"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 4. run_custom_tool (immediate execution bridge for tools created/edited in the current session)
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "run_custom_tool");
        cJSON_AddStringToObject(fn, "description",
                                "Execute any custom Lua tool by name, passing its arguments as a JSON object string in args_json. "
                                "Use this to immediately run a tool right after creating or editing it in the same conversation.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_name = cJSON_AddObjectToObject(props, "name");
        cJSON_AddStringToObject(p_name, "type", "STRING");
        cJSON_AddStringToObject(p_name, "description", "The snake_case custom tool name to execute.");

        cJSON* p_args = cJSON_AddObjectToObject(props, "args_json");
        cJSON_AddStringToObject(p_args, "type", "STRING");
        cJSON_AddStringToObject(p_args, "description", "Optional JSON object string of arguments for the tool (e.g. '{\"city\":\"Rome\"}'). Defaults to '{}'.");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("name"));
        cJSON_AddItemToArray(decls, fn);
    }

    // 5 & 6. create_tool and edit_tool (enabled when GEMINI_DEV_MODEL is configured)
    if (custom_tools_dev_is_configured()) {
        {
            cJSON* fn = cJSON_CreateObject();
            cJSON_AddStringToObject(fn, "name", "create_tool");
            cJSON_AddStringToObject(fn, "description",
                                    "Create a new custom tool on Pix from a short name and user goal.");
            cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
            cJSON_AddStringToObject(params, "type", "OBJECT");
            cJSON* props = cJSON_AddObjectToObject(params, "properties");

            cJSON* p_name = cJSON_AddObjectToObject(props, "name");
            cJSON_AddStringToObject(p_name, "type", "STRING");
            cJSON_AddStringToObject(p_name, "description", "Short snake_case tool name (e.g. 'btc_price').");

            cJSON* p_goal = cJSON_AddObjectToObject(props, "goal");
            cJSON_AddStringToObject(p_goal, "type", "STRING");
            cJSON_AddStringToObject(p_goal, "description", "Brief description of what the tool should do.");

            cJSON* req = cJSON_AddArrayToObject(params, "required");
            cJSON_AddItemToArray(req, cJSON_CreateString("name"));
            cJSON_AddItemToArray(req, cJSON_CreateString("goal"));
            cJSON_AddItemToArray(decls, fn);
        }

        {
            cJSON* fn = cJSON_CreateObject();
            cJSON_AddStringToObject(fn, "name", "edit_tool");
            cJSON_AddStringToObject(fn, "description",
                                    "Modify, enhance, or fix bugs in an existing custom Lua tool using the development model (preserves the tool's persistent data store).");
            cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
            cJSON_AddStringToObject(params, "type", "OBJECT");
            cJSON* props = cJSON_AddObjectToObject(params, "properties");

            cJSON* p_name = cJSON_AddObjectToObject(props, "name");
            cJSON_AddStringToObject(p_name, "type", "STRING");
            cJSON_AddStringToObject(p_name, "description", "The snake_case name of the existing custom tool to edit.");

            cJSON* p_inst = cJSON_AddObjectToObject(props, "instructions");
            cJSON_AddStringToObject(p_inst, "type", "STRING");
            cJSON_AddStringToObject(p_inst, "description", "Clear description of the changes, new features, or bug fix to apply.");

            cJSON* req = cJSON_AddArrayToObject(params, "required");
            cJSON_AddItemToArray(req, cJSON_CreateString("name"));
            cJSON_AddItemToArray(req, cJSON_CreateString("instructions"));
            cJSON_AddItemToArray(decls, fn);
        }
    }

    // 7. Emit native first-class functionDeclaration for every installed custom tool
    ensure_mutex();
    if (s_ct_mutex) xSemaphoreTake(s_ct_mutex, portMAX_DELAY);
    for (const auto& tool : s_tools) {
        cJSON* params_obj = cJSON_Parse(tool.parameters_json.c_str());
        if (!params_obj) continue;
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", tool.name.c_str());
        cJSON_AddStringToObject(fn, "description", tool.description.c_str());
        cJSON_AddItemToObject(fn, "parameters", params_obj);
        cJSON_AddItemToArray(decls, fn);
    }
    if (s_ct_mutex) xSemaphoreGive(s_ct_mutex);
}

String custom_tools_execute(const char* fn_name, cJSON* args) {
    if (!fn_name || fn_name[0] == '\0') return "Error: missing tool name.";

    if (strcmp(fn_name, "list_custom_tools") == 0) {
        return op_list_custom_tools();
    }
    if (strcmp(fn_name, "read_custom_tool") == 0) {
        return op_read_custom_tool(tool_get_json_string(args, "name"));
    }
    if (strcmp(fn_name, "delete_tool") == 0) {
        return op_delete_tool(tool_get_json_string(args, "name"));
    }
    if (strcmp(fn_name, "create_tool") == 0) {
        return op_create_tool(args);
    }
    if (strcmp(fn_name, "edit_tool") == 0) {
        return op_edit_tool(args);
    }
    if (strcmp(fn_name, "run_custom_tool") == 0) {
        String target = tool_get_json_string(args, "name");
        String raw_args = tool_get_json_string(args, "args_json");
        raw_args.trim();

        cJSON* parsed_args = nullptr;
        if (raw_args.length() > 0) {
            parsed_args = cJSON_Parse(raw_args.c_str());
            if (!parsed_args || !cJSON_IsObject(parsed_args)) {
                if (parsed_args) cJSON_Delete(parsed_args);
                return "Error: 'args_json' must be a valid JSON object string (e.g. '{\"key\":\"value\"}').";
            }
        }
        String res = op_run_custom_tool(target, parsed_args);
        if (parsed_args) cJSON_Delete(parsed_args);
        return res;
    }

    // Direct native invocation of a registered custom Lua tool
    return op_run_custom_tool(String(fn_name), args);
}
