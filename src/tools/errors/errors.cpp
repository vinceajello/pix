#include "errors.h"

#include <SD_MMC.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

#include "internals/audio/audio.h"
#include "internals/ssd/ssd.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/tool_utils/tool_utils.h"
#include "libraries/webtime/webtime.h"
#include "llm/geminilive.h"
#include "ui/face/ui_face.h"

namespace {

static const char* const kErrorTools[] = {"read_error", "remove_error", "clear_errors", nullptr};

static const ToolSuiteEntry kErrorsSuite = {
    "errors",
    kErrorTools,
    nullptr,
    errors_add_declarations,
    errors_execute,
    UI_FACE_TOOL_ERRORS,
    4000,
    "You have error diagnostic tools (read_error, remove_error, clear_errors) to inspect full stack/trace logs in /errors/ or clear past error records.",
    nullptr
};

// PSRAM circular log buffer
static const size_t LOG_RING_LINES = 28;
static const size_t LOG_LINE_MAX_LEN = 224;

struct LogRingBuffer {
    char lines[LOG_RING_LINES][LOG_LINE_MAX_LEN];
    size_t head;
    size_t count;
};

static LogRingBuffer* s_log_ring = nullptr;
static SemaphoreHandle_t s_log_mutex = nullptr;
static vprintf_like_t s_prev_idf_vprintf = nullptr;
static bool s_idf_hooked = false;

// Error storage & pending queue state
static SemaphoreHandle_t s_err_mutex = nullptr;
static bool s_errors_initialized = false;
static bool s_sd_ready = false;
static uint32_t s_next_id = 1;
static uint32_t s_ram_seq = 1;

static const size_t MAX_PENDING_TRACES = 8;
static std::vector<String> s_pending_traces;

// Tool-worker context state (tracks errors raised synchronously inside a tool call)
static TaskHandle_t s_tool_ctx_task = nullptr;
static bool s_tool_ctx_active = false;
static bool s_tool_ctx_had_error = false;
static String s_tool_ctx_traces;

static void ensure_log_ring() {
    if (s_log_mutex == nullptr) {
        s_log_mutex = xSemaphoreCreateMutex();
    }
    if (s_log_ring == nullptr) {
        s_log_ring = static_cast<LogRingBuffer*>(
            heap_caps_calloc(1, sizeof(LogRingBuffer), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_log_ring == nullptr) {
            s_log_ring = static_cast<LogRingBuffer*>(calloc(1, sizeof(LogRingBuffer)));
        }
    }
}

static void ensure_err_mutex() {
    if (s_err_mutex == nullptr) {
        s_err_mutex = xSemaphoreCreateMutex();
    }
}

static void append_log_ring_raw(const char* text, TickType_t wait_ticks) {
    if (!text || text[0] == '\0') return;
    if (!s_log_ring || !s_log_mutex) return;

    if (xSemaphoreTake(s_log_mutex, wait_ticks) != pdTRUE) {
        return;
    }

    // Split multi-line strings cleanly and strip trailing CR/LF
    const char* p = text;
    while (*p != '\0') {
        while (*p == '\r' || *p == '\n') ++p;
        if (*p == '\0') break;

        const char* end = p;
        while (*end != '\0' && *end != '\r' && *end != '\n') ++end;

        size_t seg_len = static_cast<size_t>(end - p);
        if (seg_len > 0) {
            char prefix[24];
            snprintf(prefix, sizeof(prefix), "[%lu ms] ", static_cast<unsigned long>(millis()));
            size_t pref_len = strlen(prefix);

            char* slot = s_log_ring->lines[s_log_ring->head];
            memcpy(slot, prefix, pref_len);
            size_t copy_len = seg_len;
            if (pref_len + copy_len >= LOG_LINE_MAX_LEN) {
                copy_len = LOG_LINE_MAX_LEN - pref_len - 1;
            }
            memcpy(slot + pref_len, p, copy_len);
            slot[pref_len + copy_len] = '\0';

            s_log_ring->head = (s_log_ring->head + 1) % LOG_RING_LINES;
            if (s_log_ring->count < LOG_RING_LINES) {
                s_log_ring->count++;
            }
        }
        p = end;
    }

    xSemaphoreGive(s_log_mutex);
}

static int idf_log_vprintf_hook(const char* fmt, va_list args) {
    char buf[200];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(buf, sizeof(buf), fmt, copy);
    va_end(copy);

    if (n > 0 && s_log_ring != nullptr && s_log_mutex != nullptr) {
        // Non-blocking lock (0 ticks) so low-level WiFi/IDF logging can never deadlock
        append_log_ring_raw(buf, 0);
    }

    if (s_prev_idf_vprintf) {
        return s_prev_idf_vprintf(fmt, args);
    }
    return vprintf(fmt, args);
}

static void collect_recent_logs(std::vector<String>& out_lines, size_t max_lines = 18) {
    out_lines.clear();
    if (!s_log_ring || !s_log_mutex) return;

    if (xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    size_t count = s_log_ring->count;
    size_t take = (count > max_lines) ? max_lines : count;
    size_t start_offset = count - take;
    size_t oldest_idx = (s_log_ring->head + LOG_RING_LINES - count) % LOG_RING_LINES;

    out_lines.reserve(take);
    for (size_t i = 0; i < take; ++i) {
        size_t idx = (oldest_idx + start_offset + i) % LOG_RING_LINES;
        out_lines.push_back(String(s_log_ring->lines[idx]));
    }

    xSemaphoreGive(s_log_mutex);
}

static const char* trim_source_path(const char* path) {
    if (!path) return "unknown";
    // Keep relative path from "src/" or "src\" if present, otherwise basename
    const char* src_fwd = strstr(path, "src/");
    if (src_fwd) return src_fwd;
    const char* src_back = strstr(path, "src\\");
    if (src_back) return src_back;

    const char* slash1 = strrchr(path, '/');
    const char* slash2 = strrchr(path, '\\');
    const char* last = (slash1 > slash2) ? slash1 : slash2;
    return last ? (last + 1) : path;
}

static String sanitize_id(const String& raw_id) {
    String s = raw_id;
    s.trim();
    if (s.endsWith(".json") || s.endsWith(".JSON")) {
        s.remove(s.length() - 5);
    }
    return tool_sanitize_id(s, 48, false);
}

static bool parse_err_num(const String& fname, uint32_t& out_num) {
    if (!fname.startsWith("err_") || !fname.endsWith(".json")) {
        return false;
    }
    String num_str = fname.substring(4, fname.length() - 5);
    if (num_str.length() == 0) return false;
    for (size_t i = 0; i < num_str.length(); ++i) {
        if (!isDigit(num_str.charAt(i))) return false;
    }
    out_num = static_cast<uint32_t>(num_str.toInt());
    return true;
}

static void collect_saved_error_nums_locked(std::vector<uint32_t>& out_nums) {
    out_nums.clear();
    if (!s_sd_ready) return;

    File dir = SD_MMC.open(ERRORS_DIR_PATH);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return;
    }

    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String fname = String(entry.name());
            int slash = fname.lastIndexOf('/');
            if (slash >= 0) fname = fname.substring(slash + 1);
            uint32_t num = 0;
            if (parse_err_num(fname, num)) {
                out_nums.push_back(num);
            }
        }
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();

    std::sort(out_nums.begin(), out_nums.end());
}

static void scan_and_prune_locked() {
    std::vector<uint32_t> nums;
    collect_saved_error_nums_locked(nums);
    if (!nums.empty()) {
        uint32_t max_num = nums.back();
        if (max_num >= s_next_id) {
            s_next_id = max_num + 1;
        }
    }

    if (nums.size() > ERRORS_MAX_SAVED_FILES) {
        size_t excess = nums.size() - ERRORS_MAX_SAVED_FILES;
        for (size_t i = 0; i < excess; ++i) {
            String old_path = String(ERRORS_DIR_PATH) + "/err_" + String(nums[i]) + ".json";
            SD_MMC.remove(old_path.c_str());
        }
    }
}

static void play_idle_error_beep() {
    // Low descending two-tone alert beep (600 Hz -> 400 Hz)
    audio_beep(600, 130);
    vTaskDelay(pdMS_TO_TICKS(60));
    audio_beep(400, 200);
}

static String build_speaking_instruction() {
    return "Explain calmly and concisely to the user in your natural spoken voice what failed and why "
           "(HAL-9000 style, 1-3 short spoken sentences). Do not read raw memory numbers, file paths, or line "
           "numbers aloud unless the user asks, but keep the full trace in mind to answer follow-up debugging questions.";
}

static String format_trace_for_gemini(const String& id,
                                      const String& timestamp,
                                      uint32_t uptime_ms,
                                      const char* mod,
                                      const String& clean_file,
                                      int line,
                                      const char* fn,
                                      int code,
                                      const String& message,
                                      const String& details,
                                      uint32_t free_heap,
                                      uint32_t free_internal,
                                      uint32_t min_free_heap,
                                      uint32_t free_psram,
                                      bool wifi_up,
                                      int wifi_rssi,
                                      const std::vector<String>& recent_logs) {
    String out;
    out.reserve(1024);
    out += "[SYSTEM ERROR TRACE ";
    out += id;
    out += "]\n";
    out += "Time: ";
    out += timestamp;
    out += " (uptime ";
    out += String(uptime_ms);
    out += " ms)\n";
    out += "Module: ";
    out += mod;
    out += "\nLocation: ";
    out += clean_file;
    out += ":";
    out += String(line);
    out += " in ";
    out += fn;
    out += "()\n";
    if (code != 0) {
        out += "Code: ";
        out += String(code);
        out += "\n";
    }
    out += "Error: ";
    out += message;
    out += "\n";
    if (details.length() > 0) {
        String det = details;
        if (det.length() > 480) {
            det = det.substring(0, 480) + "...";
        }
        out += "Details: ";
        out += det;
        out += "\n";
    }
    out += "System: free_heap=";
    out += String(free_heap);
    out += "B, free_internal=";
    out += String(free_internal);
    out += "B, min_free_heap=";
    out += String(min_free_heap);
    out += "B, free_psram=";
    out += String(free_psram);
    out += "B, wifi=";
    out += wifi_up ? ("connected (RSSI " + String(wifi_rssi) + " dBm)") : String("disconnected");
    out += "\n";

    if (!recent_logs.empty()) {
        out += "Recent Logs:\n";
        for (const auto& l : recent_logs) {
            out += "  ";
            out += l;
            out += "\n";
        }
    }
    return out;
}

static String format_saved_error_summary(cJSON* doc, const String& fallback_id) {
    String id = tool_get_json_string(doc, "error_id");
    if (id.length() == 0) id = fallback_id;
    String ts = tool_get_json_string(doc, "timestamp");
    String mod = tool_get_json_string(doc, "module");
    String file = tool_get_json_string(doc, "file");
    int line = tool_get_json_int(doc, "line", 0);
    int code = tool_get_json_int(doc, "code", 0);
    String msg = tool_get_json_string(doc, "message");

    String out = "ID: " + id;
    if (ts.length() > 0) out += " | Time: " + ts;
    if (mod.length() > 0) out += " | Module: " + mod;
    if (code != 0) out += " | Code: " + String(code);
    if (file.length() > 0) {
        out += " | At: " + file;
        if (line > 0) out += ":" + String(line);
    }
    if (msg.length() > 0) out += " | Error: " + msg;
    return out;
}

static String format_saved_error_full(cJSON* doc, const String& fallback_id) {
    String out = format_saved_error_summary(doc, fallback_id);
    String fn = tool_get_json_string(doc, "function");
    String details = tool_get_json_string(doc, "details");
    if (fn.length() > 0) out += "\nFunction: " + fn + "()";
    if (details.length() > 0) out += "\nDetails: " + details;

    cJSON* sys = cJSON_GetObjectItem(doc, "system");
    if (sys && cJSON_IsObject(sys)) {
        int fh = tool_get_json_int(sys, "free_heap", 0);
        int fi = tool_get_json_int(sys, "free_internal_heap", 0);
        int fp = tool_get_json_int(sys, "free_psram", 0);
        bool wf = tool_get_json_bool(sys, "wifi_connected", false);
        int rssi = tool_get_json_int(sys, "wifi_rssi", 0);
        out += "\nSystem: free_heap=" + String(fh) + "B, free_internal=" + String(fi) +
               "B, free_psram=" + String(fp) + "B, wifi=" +
               (wf ? ("connected (" + String(rssi) + " dBm)") : String("disconnected"));
    }

    cJSON* logs = cJSON_GetObjectItem(doc, "recent_logs");
    if (logs && cJSON_IsArray(logs) && cJSON_GetArraySize(logs) > 0) {
        out += "\nRecent Logs:";
        int n = cJSON_GetArraySize(logs);
        for (int i = 0; i < n; ++i) {
            cJSON* item = cJSON_GetArrayItem(logs, i);
            if (item && cJSON_IsString(item) && item->valuestring) {
                out += "\n  " + String(item->valuestring);
            }
        }
    }
    return out;
}

}  // namespace

void errors_log_printf(const char* fmt, ...) {
    if (!fmt) return;
    ensure_log_ring();

    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    Serial.print(buf);
    append_log_ring_raw(buf, pdMS_TO_TICKS(10));
}

bool errors_init() {
    ensure_log_ring();
    ensure_err_mutex();

    if (!s_idf_hooked) {
        s_prev_idf_vprintf = esp_log_set_vprintf(idf_log_vprintf_hook);
        s_idf_hooked = true;
    }

    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);

    // Boot always starts clean with white eyes (past /errors/ JSON files remain available as history)
    s_pending_traces.clear();

    if (ssd_init()) {
        if (!SD_MMC.exists(ERRORS_DIR_PATH)) {
            s_sd_ready = SD_MMC.mkdir(ERRORS_DIR_PATH);
        } else {
            s_sd_ready = true;
        }
    } else {
        s_sd_ready = false;
    }

    if (s_sd_ready) {
        scan_and_prune_locked();
    }

    s_errors_initialized = true;
    uint32_t next_id_snap = s_next_id;
    bool sd_ok = s_sd_ready;

    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    tool_registry_register(kErrorsSuite);
    PIX_LOGF("[Errors] Initialized (sd=%s, dir=%s, next_id=err_%lu)\n",
             sd_ok ? "OK" : "NO_SD", ERRORS_DIR_PATH, static_cast<unsigned long>(next_id_snap));
    return sd_ok;
}

void errors_begin_tool_context() {
    ensure_err_mutex();
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    s_tool_ctx_task = xTaskGetCurrentTaskHandle();
    s_tool_ctx_active = true;
    s_tool_ctx_had_error = false;
    s_tool_ctx_traces = "";
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
}

bool errors_tool_context_had_error() {
    ensure_err_mutex();
    bool had = false;
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    if (s_tool_ctx_active && s_tool_ctx_task == xTaskGetCurrentTaskHandle()) {
        had = s_tool_ctx_had_error;
    }
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
    return had;
}

bool errors_end_tool_context(String& out_trace_appendix) {
    ensure_err_mutex();
    out_trace_appendix = "";
    bool had = false;
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    if (s_tool_ctx_active && s_tool_ctx_task == xTaskGetCurrentTaskHandle()) {
        had = s_tool_ctx_had_error;
        if (had && s_tool_ctx_traces.length() > 0) {
            out_trace_appendix = "\n\n" + s_tool_ctx_traces + "\n[INSTRUCTION]: " + build_speaking_instruction();
        }
        s_tool_ctx_active = false;
        s_tool_ctx_had_error = false;
        s_tool_ctx_traces = "";
        s_tool_ctx_task = nullptr;
    }
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
    return had;
}

void errors_requeue_unsent_trace(const String& trace_block, bool play_beep) {
    if (trace_block.length() == 0) return;
    ensure_err_mutex();
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    if (s_pending_traces.size() >= MAX_PENDING_TRACES) {
        s_pending_traces.erase(s_pending_traces.begin());
    }
    s_pending_traces.push_back(trace_block);
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    ui_face_hide_image();
    ui_face_clear_tool_icon();
    if (play_beep) {
        play_idle_error_beep();
    }
}

String errors_report(const char* module,
                     const char* file,
                     int line,
                     const char* func,
                     int code,
                     const String& message,
                     const String& details,
                     bool force_idle_queue) {
    ensure_log_ring();
    ensure_err_mutex();

    const char* mod = (module && module[0] != '\0') ? module : "System";
    const char* fn = (func && func[0] != '\0') ? func : "unknown";
    String clean_file = String(trim_source_path(file));
    uint32_t uptime_ms = millis();
    String timestamp = webtime_is_synced() ? webtime_get_formatted("%Y-%m-%d %H:%M:%S")
                                           : ("uptime+" + String(uptime_ms) + "ms");

    uint32_t free_heap = ESP.getFreeHeap();
    uint32_t free_internal = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    uint32_t min_free_heap = ESP.getMinFreeHeap();
    uint32_t free_psram = ESP.getFreePsram();
    bool wifi_up = (WiFi.status() == WL_CONNECTED);
    int wifi_rssi = wifi_up ? WiFi.RSSI() : 0;

    // Log the error itself so Serial Monitor and the ring buffer always capture it
    if (code != 0) {
        PIX_LOGF("[ERROR][%s] %s:%d (%s) code=%d: %s%s%s\n",
                 mod, clean_file.c_str(), line, fn, code, message.c_str(),
                 details.length() > 0 ? " | " : "", details.c_str());
    } else {
        PIX_LOGF("[ERROR][%s] %s:%d (%s): %s%s%s\n",
                 mod, clean_file.c_str(), line, fn, message.c_str(),
                 details.length() > 0 ? " | " : "", details.c_str());
    }

    std::vector<String> recent_logs;
    collect_recent_logs(recent_logs, 18);

    // Immediately dismiss any full-screen image overlay & cyan tool icon so red eyes are visible
    ui_face_hide_image();
    ui_face_clear_tool_icon();

    String err_id;
    String trace_text;
    bool captured_in_tool_ctx = false;

    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);

    if (!s_sd_ready && ssd_init()) {
        if (!SD_MMC.exists(ERRORS_DIR_PATH)) {
            s_sd_ready = SD_MMC.mkdir(ERRORS_DIR_PATH);
        } else {
            s_sd_ready = true;
        }
    }

    if (s_sd_ready) {
        scan_and_prune_locked();
        err_id = "err_" + String(s_next_id++);
    } else {
        err_id = "err_ram_" + String(s_ram_seq++);
    }

    // Persist JSON record to /errors/err_<N>.json on SD if SD is mounted
    if (s_sd_ready) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "error_id", err_id.c_str());
        cJSON_AddStringToObject(root, "timestamp", timestamp.c_str());
        cJSON_AddNumberToObject(root, "uptime_ms", static_cast<double>(uptime_ms));
        cJSON_AddStringToObject(root, "module", mod);
        cJSON_AddStringToObject(root, "file", clean_file.c_str());
        cJSON_AddNumberToObject(root, "line", line);
        cJSON_AddStringToObject(root, "function", fn);
        cJSON_AddNumberToObject(root, "code", code);
        cJSON_AddStringToObject(root, "message", message.c_str());
        cJSON_AddStringToObject(root, "details", details.c_str());

        cJSON* sys = cJSON_AddObjectToObject(root, "system");
        cJSON_AddNumberToObject(sys, "free_heap", static_cast<double>(free_heap));
        cJSON_AddNumberToObject(sys, "free_internal_heap", static_cast<double>(free_internal));
        cJSON_AddNumberToObject(sys, "min_free_heap", static_cast<double>(min_free_heap));
        cJSON_AddNumberToObject(sys, "free_psram", static_cast<double>(free_psram));
        cJSON_AddBoolToObject(sys, "wifi_connected", wifi_up);
        cJSON_AddNumberToObject(sys, "wifi_rssi", wifi_rssi);

        cJSON* logs_arr = cJSON_AddArrayToObject(root, "recent_logs");
        for (const auto& l : recent_logs) {
            cJSON_AddItemToArray(logs_arr, cJSON_CreateString(l.c_str()));
        }

        char* json_str = cJSON_Print(root);
        cJSON_Delete(root);
        if (json_str) {
            String path = String(ERRORS_DIR_PATH) + "/" + err_id + ".json";
            File f = SD_MMC.open(path.c_str(), FILE_WRITE);
            if (f) {
                f.write(reinterpret_cast<const uint8_t*>(json_str), strlen(json_str));
                f.flush();
                f.close();
                scan_and_prune_locked();
            }
            cJSON_free(json_str);
        }
    }

    trace_text = format_trace_for_gemini(err_id, timestamp, uptime_ms, mod, clean_file, line, fn, code,
                                         message, details, free_heap, free_internal, min_free_heap,
                                         free_psram, wifi_up, wifi_rssi, recent_logs);

    if (!force_idle_queue && s_tool_ctx_active && s_tool_ctx_task == xTaskGetCurrentTaskHandle()) {
        s_tool_ctx_had_error = true;
        if (s_tool_ctx_traces.length() > 0) {
            s_tool_ctx_traces += "\n";
        }
        s_tool_ctx_traces += trace_text;
        captured_in_tool_ctx = true;
    }

    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    if (captured_in_tool_ctx) {
        // Active tool call: turn eyes red immediately without beep; toolResponse will deliver the trace
        gemini_live_notify_tool_error();
        return err_id;
    }

    // Outside a tool call: if Gemini Live session is ready, inject clientContent immediately (no beep)
    if (!force_idle_queue && gemini_live_is_ready()) {
        String live_prompt = "An internal runtime error just occurred on your ESP32 device.\n\n" +
                             trace_text + "\n[INSTRUCTION]: " + build_speaking_instruction();
        if (gemini_live_inject_error_prompt(live_prompt)) {
            return err_id;
        }
    }

    // Session is idle or closing/failing: queue trace for next BOOT press, turn eyes red, and play alert beep
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    if (s_pending_traces.size() >= MAX_PENDING_TRACES) {
        s_pending_traces.erase(s_pending_traces.begin());
    }
    s_pending_traces.push_back(trace_text);
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    play_idle_error_beep();
    return err_id;
}

bool errors_has_pending() {
    ensure_err_mutex();
    bool has = false;
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    has = !s_pending_traces.empty();
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
    return has;
}

String errors_build_pending_prompt() {
    ensure_err_mutex();
    String prompt;
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    if (!s_pending_traces.empty()) {
        prompt.reserve(1536);
        if (s_pending_traces.size() == 1) {
            prompt += "An error occurred on your ESP32 device while you were offline or during the previous session. "
                      "Speak immediately to inform the user about it.\n\n";
        } else {
            prompt += String(static_cast<unsigned>(s_pending_traces.size())) +
                      " errors occurred on your ESP32 device while you were offline or during the previous session. "
                      "Speak immediately to summarize what happened.\n\n";
        }
        for (size_t i = 0; i < s_pending_traces.size(); ++i) {
            if (i > 0) prompt += "\n";
            prompt += s_pending_traces[i];
        }
        prompt += "\n[INSTRUCTION]: " + build_speaking_instruction();
    }
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
    return prompt;
}

void errors_clear_pending() {
    ensure_err_mutex();
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    s_pending_traces.clear();
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
}

int errors_count() {
    if (!s_errors_initialized) errors_init();
    ensure_err_mutex();
    int count = 0;
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    std::vector<uint32_t> nums;
    collect_saved_error_nums_locked(nums);
    count = static_cast<int>(nums.size());
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);
    return count;
}

String read_error(const String& error_id) {
    if (!s_errors_initialized) errors_init();

    String clean_id = sanitize_id(error_id);
    ensure_err_mutex();
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);

    if (!s_sd_ready) {
        if (s_err_mutex) xSemaphoreGive(s_err_mutex);
        return "No SD card mounted for /errors storage.";
    }

    if (clean_id.length() > 0) {
        String path = String(ERRORS_DIR_PATH) + "/" + clean_id + ".json";
        if (!SD_MMC.exists(path.c_str())) {
            if (s_err_mutex) xSemaphoreGive(s_err_mutex);
            return "Error record '" + clean_id + "' not found.";
        }
        File f = SD_MMC.open(path.c_str(), FILE_READ);
        if (!f || f.isDirectory()) {
            if (f) f.close();
            if (s_err_mutex) xSemaphoreGive(s_err_mutex);
            return "Failed to open error record '" + clean_id + "'.";
        }
        String content;
        content.reserve(f.size() + 1);
        while (f.available()) {
            content += static_cast<char>(f.read());
        }
        f.close();
        if (s_err_mutex) xSemaphoreGive(s_err_mutex);

        cJSON* doc = cJSON_Parse(content.c_str());
        if (!doc || !cJSON_IsObject(doc)) {
            if (doc) cJSON_Delete(doc);
            return content;
        }
        String out = format_saved_error_full(doc, clean_id);
        cJSON_Delete(doc);
        return out;
    }

    std::vector<uint32_t> nums;
    collect_saved_error_nums_locked(nums);
    if (nums.empty()) {
        if (s_err_mutex) xSemaphoreGive(s_err_mutex);
        return "(No recorded errors)";
    }

    // List newest first (up to 15 summaries so toolResponse stays compact; pass error_id for full trace)
    String out;
    size_t total = nums.size();
    size_t shown = 0;
    for (int i = static_cast<int>(total) - 1; i >= 0 && shown < 15; --i) {
        String id = "err_" + String(nums[static_cast<size_t>(i)]);
        String path = String(ERRORS_DIR_PATH) + "/" + id + ".json";
        File f = SD_MMC.open(path.c_str(), FILE_READ);
        if (f && !f.isDirectory()) {
            String content;
            content.reserve(f.size() + 1);
            while (f.available()) {
                content += static_cast<char>(f.read());
            }
            f.close();
            cJSON* doc = cJSON_Parse(content.c_str());
            if (doc && cJSON_IsObject(doc)) {
                ++shown;
                out += String(shown) + ". " + format_saved_error_summary(doc, id) + "\n";
            }
            if (doc) cJSON_Delete(doc);
        } else if (f) {
            f.close();
        }
    }

    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    String header = "Saved error records (" + String(static_cast<unsigned>(total)) + " total";
    if (total > shown) {
        header += ", showing latest " + String(static_cast<unsigned>(shown));
    }
    header += "; call read_error with error_id for full trace & logs):\n";
    return header + out;
}

bool remove_error(const String& error_id) {
    if (!s_errors_initialized) errors_init();

    String clean_id = sanitize_id(error_id);
    if (clean_id.length() == 0) return false;
    String path = String(ERRORS_DIR_PATH) + "/" + clean_id + ".json";

    ensure_err_mutex();
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);
    bool ok = s_sd_ready && SD_MMC.exists(path.c_str()) && SD_MMC.remove(path.c_str());
    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    PIX_LOGF("[Errors] Remove %s (%s)\n", clean_id.c_str(), ok ? "OK" : "NOT FOUND");
    return ok;
}

int clear_errors() {
    if (!s_errors_initialized) errors_init();

    ensure_err_mutex();
    if (s_err_mutex) xSemaphoreTake(s_err_mutex, portMAX_DELAY);

    std::vector<uint32_t> nums;
    collect_saved_error_nums_locked(nums);
    int deleted = 0;
    for (uint32_t n : nums) {
        String p = String(ERRORS_DIR_PATH) + "/err_" + String(n) + ".json";
        if (SD_MMC.remove(p.c_str())) {
            ++deleted;
        }
    }
    s_pending_traces.clear();

    if (s_err_mutex) xSemaphoreGive(s_err_mutex);

    PIX_LOGF("[Errors] Cleared %d error record(s)\n", deleted);
    return deleted;
}

void errors_add_declarations(cJSON* setup_obj) {
    if (!setup_obj) return;

    cJSON* decls = tool_get_or_create_function_declarations(setup_obj);

    // 1. read_error
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "read_error");
        cJSON_AddStringToObject(fn, "description",
                                "Read saved error records from /errors/. Omit error_id to list recent errors, or pass a specific error_id (e.g. err_1) to inspect the full diagnostic trace, system memory/Wi-Fi snapshot, and recent logs.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "error_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "Optional error_id (e.g. err_1). Leave empty to list recent errors.");

        cJSON_AddItemToArray(decls, fn);
    }

    // 2. remove_error
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "remove_error");
        cJSON_AddStringToObject(fn, "description", "Delete a single saved error record from /errors/ by its error_id.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON* props = cJSON_AddObjectToObject(params, "properties");

        cJSON* p_id = cJSON_AddObjectToObject(props, "error_id");
        cJSON_AddStringToObject(p_id, "type", "STRING");
        cJSON_AddStringToObject(p_id, "description", "The error_id to remove (e.g. err_1).");

        cJSON* req = cJSON_AddArrayToObject(params, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString("error_id"));

        cJSON_AddItemToArray(decls, fn);
    }

    // 3. clear_errors
    {
        cJSON* fn = cJSON_CreateObject();
        cJSON_AddStringToObject(fn, "name", "clear_errors");
        cJSON_AddStringToObject(fn, "description", "Delete all saved error records in /errors/.");
        cJSON* params = cJSON_AddObjectToObject(fn, "parameters");
        cJSON_AddStringToObject(params, "type", "OBJECT");
        cJSON_AddObjectToObject(params, "properties");
        cJSON_AddItemToArray(decls, fn);
    }
}

String errors_execute(const char* name, cJSON* args) {
    if (!name) return "Error: missing tool name";

    if (strcmp(name, "read_error") == 0) {
        return read_error(tool_get_json_string(args, "error_id"));
    }

    if (strcmp(name, "remove_error") == 0) {
        String id = tool_get_json_string(args, "error_id");
        if (id.length() == 0) return "Error: missing string argument 'error_id'";
        bool ok = remove_error(id);
        return ok ? ("Error record '" + id + "' removed.") : ("Error record '" + id + "' not found.");
    }

    if (strcmp(name, "clear_errors") == 0) {
        int cleared = clear_errors();
        return "Cleared " + String(cleared) + " error record(s).";
    }

    return String("Error: unknown tool ") + name;
}
