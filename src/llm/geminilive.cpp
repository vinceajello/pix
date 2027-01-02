#include "llm/geminilive.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <cJSON.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <mbedtls/base64.h>

#include <vector>

#include "internals/audio/audio.h"
#include "internals/buttons/buttons.h"
#include "internals/mic/mic.h"
#include "libraries/http/http_client.h"
#include "libraries/tool_utils/tool_registry.h"
#include "libraries/webtime/webtime.h"
#include "tools/errors/errors.h"
#include "tools/images/images.h"
#include "tools/memory/memory_tools.h"
#include "tools/notifications/notifications.h"
#include "ui/face/ui_face.h"

// ============================================================================
// Configuration & State
// ============================================================================

static String s_api_key = "";
static String s_model = "models/gemini-2.5-flash-native-audio-preview-12-2025";
static String s_voice = "";
static String s_system_instruction = "";

enum LiveState { LIVE_IDLE = 0, LIVE_CONNECTING, LIVE_ACTIVE, LIVE_ERROR };

static volatile LiveState s_state = LIVE_IDLE;
static volatile bool s_stop_requested = false;
static volatile bool s_user_stop_requested = false;
static volatile bool s_setup_complete = false;
static volatile bool s_ai_speaking = false;
static volatile uint32_t s_last_spk_active_ms = 0;
static volatile float s_output_level = 0.0f;
static const uint32_t ECHO_TAIL_COOLDOWN_MS = 220;  // Tight echo tail for faster turn-taking

// Active error-speaking state machine (keeps eyes red while Pix speaks about an error)
static volatile bool s_error_visual_active = false;
static volatile bool s_error_awaiting_turn_complete = false;
static volatile bool s_error_waiting_first_audio = false;
static volatile bool s_error_turn_server_done = false;
static volatile bool s_error_sent_from_pending = false;
static volatile uint32_t s_error_sent_ms = 0;
static volatile bool s_ws_session_error_reported = false;

// ============================================================================
// PSRAM Buffers & Audio Ring Buffer (16kHz Mono Playback)
// ============================================================================

static const uint32_t MIC_SAMPLE_RATE = 16000;
static const size_t MIC_CHUNK_SAMPLES = 256;          // 16ms per DMA read
static const size_t MIC_SEND_SAMPLES = 512;           // 32ms per WebSocket frame (low-latency streaming)
static const size_t WS_RX_BUF_SIZE = 256 * 1024;      // 256KB PSRAM buffer for incoming JSON/audio frames
static const size_t WS_AUDIO_TX_BUF_SIZE = 4 * 1024;  // 4KB PSRAM buffer for 32ms PCM16 base64 audio frames
static const size_t WS_MASK_BUF_SIZE = 96 * 1024;     // 96KB PSRAM frame-masking buffer (setup, toolResponse, audio)
static const size_t PCM_DECODE_BUF_SIZE = 64 * 1024;

static uint8_t* s_ws_rx_buf = nullptr;
static char* s_ws_tx_buf = nullptr;
static uint8_t* s_ws_mask_buf = nullptr;
static int16_t* s_pcm_decode_buf = nullptr;
static int16_t* s_pcm_resample_buf = nullptr;
static int16_t* s_mic_accum_buf = nullptr;

// Speaker playback ring buffer (16kHz mono samples in PSRAM)
static const size_t SPEAKER_RING_CAPACITY = 480000;  // 30.0 seconds @ 16kHz (~960KB PSRAM) to absorb faster-than-realtime bursts
static int16_t* s_ring_buf = nullptr;
static volatile size_t s_ring_head = 0;
static volatile size_t s_ring_tail = 0;
static volatile size_t s_ring_count = 0;
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

// 24kHz -> 16kHz fast nearest-neighbor decimator + robotic DSP state
static uint8_t s_decim_phase = 0;
static uint16_t s_robot_phase = 0;
static int16_t s_hold_sample = 0;
static bool s_hold_toggle = false;

// Background Tasks & Async Tool Worker
static TaskHandle_t s_ws_task = nullptr;
static TaskHandle_t s_speaker_task = nullptr;
static TaskHandle_t s_tool_worker_task = nullptr;
static volatile bool s_tasks_running = false;
static bool s_boot_btn_prev = false;

struct ToolCallRequest {
    uint32_t session_id;
    String call_id;
    String fn_name;
    String args_json;
};

struct ToolCallResult {
    uint32_t session_id;
    String call_id;
    String fn_name;
    String result;
    String trace_appendix;
    bool had_error;
    bool stop_session;
};

static QueueHandle_t s_tool_req_q = nullptr;
static QueueHandle_t s_tool_resp_q = nullptr;
static QueueHandle_t s_error_inject_q = nullptr;
static SemaphoreHandle_t s_cancel_mux = nullptr;
static std::vector<String> s_cancelled_ids;
static volatile uint32_t s_session_id = 0;
static volatile int s_pending_tool_calls = 0;

static void clear_cancelled_ids() {
    if (s_cancel_mux) xSemaphoreTake(s_cancel_mux, portMAX_DELAY);
    s_cancelled_ids.clear();
    if (s_cancel_mux) xSemaphoreGive(s_cancel_mux);
}

static void add_cancelled_id(const String& id) {
    if (id.length() == 0) return;
    if (s_cancel_mux) xSemaphoreTake(s_cancel_mux, portMAX_DELAY);
    if (s_cancelled_ids.size() < 32) {
        s_cancelled_ids.push_back(id);
    }
    if (s_cancel_mux) xSemaphoreGive(s_cancel_mux);
}

static bool is_call_cancelled(const String& id) {
    if (id.length() == 0) return false;
    bool found = false;
    if (s_cancel_mux) xSemaphoreTake(s_cancel_mux, portMAX_DELAY);
    for (const auto& cid : s_cancelled_ids) {
        if (cid == id) {
            found = true;
            break;
        }
    }
    if (s_cancel_mux) xSemaphoreGive(s_cancel_mux);
    return found;
}

static void tool_worker_task_func(void* /*param*/) {
    ToolCallRequest* req = nullptr;
    while (true) {
        if (xQueueReceive(s_tool_req_q, &req, portMAX_DELAY) != pdTRUE || req == nullptr) {
            continue;
        }

        if (req->session_id != s_session_id) {
            delete req;
            continue;
        }

        auto* res = new ToolCallResult();
        res->session_id = req->session_id;
        res->call_id = req->call_id;
        res->fn_name = req->fn_name;
        res->had_error = false;
        res->stop_session = false;

        if (is_call_cancelled(req->call_id)) {
            PIX_LOGF("[GeminiLive] Skipping cancelled tool call: %s (id=%s)\n", req->fn_name.c_str(), req->call_id.c_str());
            res->result = "Cancelled";
        } else {
            cJSON* args_obj = (req->args_json.length() > 0) ? cJSON_Parse(req->args_json.c_str()) : nullptr;
            bool stop_session = false;
            errors_begin_tool_context();
            res->result = tool_registry_execute(req->fn_name.c_str(), args_obj, &stop_session);
            String trace_appendix;
            res->had_error = errors_end_tool_context(trace_appendix);
            if (res->had_error) {
                res->trace_appendix = trace_appendix;
                res->result += trace_appendix;
                res->stop_session = false;  // Keep session alive so Pix speaks about the error
            } else {
                res->stop_session = stop_session;
            }
            if (args_obj) cJSON_Delete(args_obj);
            PIX_LOGF("[GeminiLive] ToolResult (%s): %s\n", req->fn_name.c_str(), res->result.c_str());
        }

        delete req;

        if (xQueueSend(s_tool_resp_q, &res, pdMS_TO_TICKS(5000)) != pdTRUE) {
            PIX_LOGLN("[GeminiLive] Error: tool response queue full, dropping result.");
            if (res->had_error && res->trace_appendix.length() > 0) {
                errors_requeue_unsent_trace(res->trace_appendix, !gemini_live_is_active());
            }
            delete res;
        }
    }
}

// ============================================================================
// Speaker Ring Buffer & Fast Robotic Audio Degradation (24kHz -> 16kHz -> 8kHz S&H)
// ============================================================================

static void ring_clear() {
    portENTER_CRITICAL(&s_ring_mux);
    s_ring_head = 0;
    s_ring_tail = 0;
    s_ring_count = 0;
    s_decim_phase = 0;
    s_robot_phase = 0;
    s_hold_sample = 0;
    s_hold_toggle = false;
    portEXIT_CRITICAL(&s_ring_mux);
    s_output_level = 0.0f;
}

static size_t ring_push(const int16_t* samples, size_t count) {
    if (s_ring_buf == nullptr || count == 0) return 0;
    portENTER_CRITICAL(&s_ring_mux);
    size_t free_space = SPEAKER_RING_CAPACITY - s_ring_count;
    size_t to_write = (count < free_space) ? count : free_space;
    for (size_t i = 0; i < to_write; ++i) {
        s_ring_buf[s_ring_head] = samples[i];
        s_ring_head = (s_ring_head + 1) % SPEAKER_RING_CAPACITY;
    }
    s_ring_count += to_write;
    portEXIT_CRITICAL(&s_ring_mux);
    return to_write;
}

static size_t ring_pop(int16_t* out, size_t max_count) {
    if (s_ring_buf == nullptr || max_count == 0) return 0;
    portENTER_CRITICAL(&s_ring_mux);
    size_t to_read = (max_count < s_ring_count) ? max_count : s_ring_count;
    for (size_t i = 0; i < to_read; ++i) {
        out[i] = s_ring_buf[s_ring_tail];
        s_ring_tail = (s_ring_tail + 1) % SPEAKER_RING_CAPACITY;
    }
    s_ring_count -= to_read;
    portEXIT_CRITICAL(&s_ring_mux);
    return to_read;
}

/**
 * @brief Ultra-fast integer-only 24kHz -> 16kHz decimation with robotic degradation:
 *  1. Zero-order 3:2 decimation (skips every 3rd sample, zero interpolation math).
 *  2. 2x sample-and-hold (8kHz effective bandwidth for retro-droid texture & half DSP cost).
 *  3. Subtle 85Hz integer triangle ring-modulation + 9-bit quantization for crisp robotic voice.
 */
static void push_24k_pcm_to_speaker(const int16_t* pcm24k, size_t num_samples) {
    if (num_samples == 0 || s_pcm_resample_buf == nullptr) return;

    size_t out_idx = 0;
    for (size_t i = 0; i < num_samples; ++i) {
        // 3:2 nearest-neighbor decimation: keep phase 0 and 1, drop phase 2
        if (s_decim_phase == 2) {
            s_decim_phase = 0;
            continue;
        }
        s_decim_phase++;

        int16_t sample;
        if (!s_hold_toggle) {
            // Compute robotic modulation only on even samples (half CPU work!)
            int32_t s = pcm24k[i];

            // Fast 85Hz triangle carrier (period = 188 samples @ 16kHz -> 94 half-period)
            // Modulates gain smoothly between ~72% and 100% (range 92..128 / 128)
            uint16_t p = s_robot_phase;
            s_robot_phase = (p + 2 >= 188) ? 0 : (p + 2);
            int32_t tri = (p < 94) ? p : (188 - p);  // 0..94
            int32_t mod = 92 + ((tri * 36) / 94);    // 92..128

            s = (s * mod) >> 7;

            // Light 9-bit bit-crush for clean digital robotic crispness
            s &= ~0x007F;
            if (s > 32767)
                s = 32767;
            else if (s < -32768)
                s = -32768;

            s_hold_sample = (int16_t)s;
            sample = s_hold_sample;
        } else {
            // Sample-and-hold repeat (8kHz lo-fi droid character)
            sample = s_hold_sample;
        }
        s_hold_toggle = !s_hold_toggle;

        s_pcm_resample_buf[out_idx++] = sample;
    }

    if (out_idx > 0) {
        ring_push(s_pcm_resample_buf, out_idx);
    }
}

static void speaker_task_func(void* param) {
    const size_t BLOCK = 64;  // 4ms block @ 16kHz for minimal playback latency
    int16_t mono[BLOCK];
    int16_t stereo[BLOCK * 2];
    bool was_playing = false;

    i2s_chan_handle_t tx_chan = audio_get_tx_channel();
    audio_set_pa_enabled(true);

    while (!s_stop_requested) {
        size_t got = ring_pop(mono, BLOCK);
        if (got > 0 && tx_chan != nullptr) {
            was_playing = true;
            s_last_spk_active_ms = millis();

            uint32_t sum_abs = 0;
            for (size_t i = 0; i < got; ++i) {
                int16_t sample = mono[i];
                sum_abs += (uint32_t)(sample < 0 ? -sample : sample);
                stereo[i * 2] = sample;
                stereo[i * 2 + 1] = sample;
            }
            float lvl = (float)(sum_abs / got) / 9500.0f;
            if (lvl > 1.0f) lvl = 1.0f;
            s_output_level = lvl;

            size_t written = 0;
            i2s_channel_write(tx_chan, stereo, got * sizeof(int16_t) * 2, &written, pdMS_TO_TICKS(30));
            s_last_spk_active_ms = millis();
        } else {
            s_output_level = 0.0f;
            if (was_playing && tx_chan != nullptr) {
                memset(stereo, 0, sizeof(stereo));
                size_t written = 0;
                i2s_channel_write(tx_chan, stereo, sizeof(stereo), &written, pdMS_TO_TICKS(10));
                s_last_spk_active_ms = millis();
                was_playing = false;
            }
            vTaskDelay(pdMS_TO_TICKS(1));  // 1ms wakeup for instant playback start
        }
    }

    s_output_level = 0.0f;
    s_speaker_task = nullptr;
    vTaskDelete(NULL);
}

// ============================================================================
// Lightweight RFC6455 WebSocket Client over WiFiClientSecure
// ============================================================================

static bool ws_read_line(WiFiClientSecure& client, char* buf, size_t max_len, uint32_t timeout_ms) {
    size_t pos = 0;
    uint32_t start = millis();
    while (millis() - start < timeout_ms) {
        if (s_stop_requested) return false;
        int avail = client.available();
        if (avail > 0) {
            int c = client.read();
            if (c < 0) continue;
            if (c == '\n') {
                if (pos > 0 && buf[pos - 1] == '\r') pos--;
                buf[pos] = '\0';
                return true;
            }
            if (pos < max_len - 1) {
                buf[pos++] = (char)c;
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    buf[pos] = '\0';
    return (pos > 0);
}

static bool ws_read_exact(WiFiClientSecure& client, uint8_t* dst, size_t len, uint32_t timeout_ms) {
    size_t got = 0;
    uint32_t start = millis();
    while (got < len && (millis() - start < timeout_ms)) {
        if (s_stop_requested) return false;
        int avail = client.available();
        if (avail > 0) {
            int n = client.read(dst + got, len - got);
            if (n > 0) {
                got += (size_t)n;
            }
        } else {
            if (!client.connected()) return false;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    return (got == len);
}

static bool ws_send_frame(WiFiClientSecure& client, uint8_t opcode, const uint8_t* payload, size_t len) {
    if (!client.connected() || s_ws_mask_buf == nullptr) {
        return false;
    }
    if (len + 16 > WS_MASK_BUF_SIZE) {
        PIX_LOGF("[GeminiLive] Error: ws_send_frame overflow (len=%u, max=%u)\n",
                 (unsigned)len, (unsigned)(WS_MASK_BUF_SIZE - 16));
        return false;
    }

    uint8_t header[14];
    size_t hdr_len = 0;
    header[0] = 0x80 | (opcode & 0x0F);

    if (len < 126) {
        header[1] = 0x80 | (uint8_t)len;
        hdr_len = 2;
    } else if (len <= 65535) {
        header[1] = 0x80 | 126;
        header[2] = (uint8_t)((len >> 8) & 0xFF);
        header[3] = (uint8_t)(len & 0xFF);
        hdr_len = 4;
    } else {
        header[1] = 0x80 | 127;
        uint64_t len64 = (uint64_t)len;
        for (int i = 0; i < 8; ++i) {
            header[2 + i] = (uint8_t)((len64 >> (56 - i * 8)) & 0xFF);
        }
        hdr_len = 10;
    }

    uint32_t r = esp_random();
    uint8_t mask[4] = {(uint8_t)(r & 0xFF), (uint8_t)((r >> 8) & 0xFF), (uint8_t)((r >> 16) & 0xFF), (uint8_t)((r >> 24) & 0xFF)};
    memcpy(header + hdr_len, mask, 4);
    hdr_len += 4;

    memcpy(s_ws_mask_buf, header, hdr_len);
    for (size_t i = 0; i < len; ++i) {
        s_ws_mask_buf[hdr_len + i] = payload[i] ^ mask[i & 3];
    }

    size_t total = hdr_len + len;
    size_t sent = 0;
    while (sent < total && client.connected()) {
        size_t n = client.write(s_ws_mask_buf + sent, total - sent);
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
            if (!client.connected()) return false;
        } else {
            sent += n;
        }
    }
    return (sent == total);
}

static bool ws_connect(WiFiClientSecure& client, const char* host, uint16_t port, const String& path) {
    if (WiFi.status() != WL_CONNECTED) {
        s_ws_session_error_reported = true;
        PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Cannot connect to Gemini Live: Wi-Fi is not connected", host);
        return false;
    }

    uint32_t t0 = millis();
    http_configure_tls(client);
    client.setNoDelay(true);
    client.setTimeout(5);

    if (!client.connect(host, port, 6000)) {
        char err_buf[128] = {0};
        int tls_err = client.lastError(err_buf, sizeof(err_buf));
        s_ws_session_error_reported = true;
        PIX_REPORT_SESSION_ERROR("GeminiLive", tls_err, "TLS handshake with Gemini Live server failed",
                                 err_buf[0] ? String(err_buf) : String("Host: ") + host);
        return false;
    }

    uint8_t rand_bytes[16];
    for (int i = 0; i < 16; i += 4) {
        uint32_t r = esp_random();
        memcpy(rand_bytes + i, &r, 4);
    }
    char ws_key[32];
    size_t key_len = 0;
    mbedtls_base64_encode((unsigned char*)ws_key, sizeof(ws_key), &key_len, rand_bytes, 16);
    ws_key[key_len] = '\0';

    client.print("GET ");
    client.print(path);
    client.print(" HTTP/1.1\r\nHost: ");
    client.print(host);
    client.print("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ");
    client.print(ws_key);
    client.print("\r\nSec-WebSocket-Version: 13\r\n\r\n");
    client.flush();

    char line[256];
    if (!ws_read_line(client, line, sizeof(line), 5000)) {
        client.stop();
        if (!s_stop_requested) {
            s_ws_session_error_reported = true;
            PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Gemini Live WebSocket upgrade handshake timed out", host);
        }
        return false;
    }
    if (strstr(line, "101") == nullptr) {
        int http_code = 0;
        const char* sp = strchr(line, ' ');
        if (sp) http_code = atoi(sp + 1);
        client.stop();
        s_ws_session_error_reported = true;
        PIX_REPORT_SESSION_ERROR("GeminiLive", http_code, "Gemini Live WebSocket upgrade rejected", line);
        return false;
    }

    while (ws_read_line(client, line, sizeof(line), 2000)) {
        if (line[0] == '\0') break;
    }

    PIX_LOGF("[GeminiLive] WebSocket ready in %u ms\n", (unsigned)(millis() - t0));
    return true;
}

// ============================================================================
// Gemini Live JSON Protocol Handlers
// ============================================================================

static void activate_error_turn_tracking(bool from_pending) {
    s_error_visual_active = true;
    s_error_awaiting_turn_complete = true;
    s_error_waiting_first_audio = true;
    s_error_turn_server_done = false;
    if (from_pending) {
        s_error_sent_from_pending = true;
    }
    s_error_sent_ms = millis();
}

static bool send_client_text_turn(WiFiClientSecure& client, const String& text) {
    if (text.length() == 0 || s_stop_requested || !client.connected()) {
        return false;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON* cc = cJSON_AddObjectToObject(root, "clientContent");
    cJSON* turns = cJSON_AddArrayToObject(cc, "turns");
    cJSON* turn = cJSON_CreateObject();
    cJSON_AddStringToObject(turn, "role", "user");
    cJSON* parts = cJSON_AddArrayToObject(turn, "parts");
    cJSON* part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "text", text.c_str());
    cJSON_AddItemToArray(parts, part);
    cJSON_AddItemToArray(turns, turn);
    cJSON_AddBoolToObject(cc, "turnComplete", true);

    char* json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) {
        return false;
    }

    bool sent = ws_send_frame(client, 0x1, reinterpret_cast<const uint8_t*>(json_str), strlen(json_str));
    cJSON_free(json_str);
    return sent;
}

static bool send_single_tool_response(WiFiClientSecure& client, const char* call_id, const char* fn_name, const char* result_str) {
    cJSON* resp_root = cJSON_CreateObject();
    cJSON* tool_resp = cJSON_AddObjectToObject(resp_root, "toolResponse");
    cJSON* fn_resps = cJSON_AddArrayToObject(tool_resp, "functionResponses");

    cJSON* resp_item = cJSON_CreateObject();
    cJSON_AddStringToObject(resp_item, "id", call_id ? call_id : "");
    cJSON_AddStringToObject(resp_item, "name", fn_name ? fn_name : "");
    cJSON* resp_payload = cJSON_AddObjectToObject(resp_item, "response");
    cJSON_AddStringToObject(resp_payload, "result", result_str ? result_str : "");
    cJSON_AddItemToArray(fn_resps, resp_item);

    bool sent = false;
    char* resp_json = cJSON_PrintUnformatted(resp_root);
    cJSON_Delete(resp_root);
    if (resp_json) {
        if (!s_stop_requested) {
            sent = ws_send_frame(client, 0x1, (const uint8_t*)resp_json, strlen(resp_json));
        }
        cJSON_free(resp_json);
    }
    return sent;
}

static void handle_gemini_message(WiFiClientSecure& client, const char* json_str, size_t len) {
    cJSON* root = cJSON_ParseWithLength(json_str, len);
    if (!root) {
        return;
    }

    if (cJSON_GetObjectItem(root, "setupComplete") != nullptr) {
        s_setup_complete = true;
        s_state = LIVE_ACTIVE;
        PIX_LOGLN("[GeminiLive] Session ready (setupComplete)");

        // If errors were queued while idle (or from a dropped session), switch eyes back to red
        // and immediately send clientContent so Pix speaks first without waiting for user audio.
        if (errors_has_pending()) {
            String pending_prompt = errors_build_pending_prompt();
            if (pending_prompt.length() > 0) {
                activate_error_turn_tracking(true);
                if (send_client_text_turn(client, pending_prompt)) {
                    PIX_LOGLN("[GeminiLive] Dispatched queued error trace(s) to Gemini Live");
                } else {
                    s_error_awaiting_turn_complete = false;
                    s_error_waiting_first_audio = false;
                }
            }
        } else {
            audio_beep(1800, 25);
        }
    }

    // Handle Tool Calls from Gemini asynchronously via FreeRTOS worker queue
    cJSON* tool_call = cJSON_GetObjectItem(root, "toolCall");
    if (tool_call && cJSON_IsObject(tool_call)) {
        cJSON* fn_calls = cJSON_GetObjectItem(tool_call, "functionCalls");
        if (fn_calls && cJSON_IsArray(fn_calls)) {
            int count = cJSON_GetArraySize(fn_calls);
            for (int i = 0; i < count; ++i) {
                cJSON* fc = cJSON_GetArrayItem(fn_calls, i);
                if (!fc) continue;
                cJSON* id_obj = cJSON_GetObjectItem(fc, "id");
                cJSON* name_obj = cJSON_GetObjectItem(fc, "name");
                cJSON* args_obj = cJSON_GetObjectItem(fc, "args");

                const char* call_id = (id_obj && cJSON_IsString(id_obj)) ? id_obj->valuestring : "";
                const char* fn_name = (name_obj && cJSON_IsString(name_obj)) ? name_obj->valuestring : "";

                String args_serialized = "{}";
                if (args_obj) {
                    char* args_str = cJSON_PrintUnformatted(args_obj);
                    if (args_str) {
                        args_serialized = String(args_str);
                        cJSON_free(args_str);
                    }
                }

                PIX_LOGF("[GeminiLive] ToolCall: %s (id=%s)\n", fn_name, call_id);
                PIX_LOGF("[GeminiLive] ToolArgs (%s): %s\n", fn_name, args_serialized.c_str());

                auto* req = new ToolCallRequest();
                req->session_id = s_session_id;
                req->call_id = String(call_id);
                req->fn_name = String(fn_name);
                req->args_json = args_serialized;

                if (s_tool_req_q && xQueueSend(s_tool_req_q, &req, 0) == pdTRUE) {
                    s_pending_tool_calls = s_pending_tool_calls + 1;
                } else {
                    delete req;
                    errors_begin_tool_context();
                    PIX_REPORT_ERROR("GeminiLive", 0, "Tool worker queue overflow", String("Tool: ") + fn_name);
                    String trace_appendix;
                    errors_end_tool_context(trace_appendix);
                    String err_resp = String("Error: tool worker queue is full.") + trace_appendix;
                    activate_error_turn_tracking(false);
                    send_single_tool_response(client, call_id, fn_name, err_resp.c_str());
                }
            }
        }
    }

    // Log server-side goAway or toolCallCancellation messages if present
    cJSON* go_away = cJSON_GetObjectItem(root, "goAway");
    if (go_away) {
        char* ga_str = cJSON_PrintUnformatted(go_away);
        if (ga_str) {
            Serial.printf("[GeminiLive] Server goAway: %s\n", ga_str);
            cJSON_free(ga_str);
        }
    }
    cJSON* cancel_obj = cJSON_GetObjectItem(root, "toolCallCancellation");
    if (cancel_obj) {
        cJSON* ids = cJSON_GetObjectItem(cancel_obj, "ids");
        if (ids && cJSON_IsArray(ids)) {
            int n = cJSON_GetArraySize(ids);
            for (int i = 0; i < n; ++i) {
                cJSON* id_item = cJSON_GetArrayItem(ids, i);
                if (id_item && cJSON_IsString(id_item) && id_item->valuestring) {
                    add_cancelled_id(String(id_item->valuestring));
                }
            }
        }
        char* c_str = cJSON_PrintUnformatted(cancel_obj);
        if (c_str) {
            Serial.printf("[GeminiLive] Server toolCallCancellation: %s\n", c_str);
            cJSON_free(c_str);
        }
    }

    cJSON* server_content = cJSON_GetObjectItem(root, "serverContent");
    if (server_content && cJSON_IsObject(server_content)) {
        cJSON* interrupted = cJSON_GetObjectItem(server_content, "interrupted");
        if (interrupted && cJSON_IsTrue(interrupted)) {
            PIX_LOGLN("[GeminiLive] Barge-in! Flushing speaker buffer.");
            ring_clear();
            s_ai_speaking = false;
            if (s_error_awaiting_turn_complete) {
                s_error_waiting_first_audio = false;
                s_error_turn_server_done = true;
            }
        }

        cJSON* model_turn = cJSON_GetObjectItem(server_content, "modelTurn");
        if (model_turn && cJSON_IsObject(model_turn)) {
            cJSON* parts = cJSON_GetObjectItem(model_turn, "parts");
            if (parts && cJSON_IsArray(parts)) {
                int count = cJSON_GetArraySize(parts);
                for (int i = 0; i < count; ++i) {
                    cJSON* part = cJSON_GetArrayItem(parts, i);
                    if (!part) continue;

                    cJSON* inline_data = cJSON_GetObjectItem(part, "inlineData");
                    if (inline_data && cJSON_IsObject(inline_data)) {
                        cJSON* data_obj = cJSON_GetObjectItem(inline_data, "data");
                        if (data_obj && cJSON_IsString(data_obj) && data_obj->valuestring) {
                            const char* b64 = data_obj->valuestring;
                            size_t b64_len = strlen(b64);
                            size_t decoded_len = 0;
                            if (b64_len > 0 && s_pcm_decode_buf != nullptr) {
                                int rc = mbedtls_base64_decode((unsigned char*)s_pcm_decode_buf, PCM_DECODE_BUF_SIZE, &decoded_len,
                                                               (const unsigned char*)b64, b64_len);
                                if (rc == 0 && decoded_len >= 2) {
                                    s_ai_speaking = true;
                                    s_error_waiting_first_audio = false;
                                    s_last_spk_active_ms = millis();
                                    push_24k_pcm_to_speaker(s_pcm_decode_buf, decoded_len / sizeof(int16_t));
                                }
                            }
                        }
                    }
                }
            }
        }

        cJSON* turn_complete = cJSON_GetObjectItem(server_content, "turnComplete");
        if (turn_complete && cJSON_IsTrue(turn_complete)) {
            s_ai_speaking = false;
            if (s_error_awaiting_turn_complete) {
                s_error_waiting_first_audio = false;
                s_error_turn_server_done = true;
            }
        }
    }

    cJSON* err_obj = cJSON_GetObjectItem(root, "error");
    if (err_obj && cJSON_IsObject(err_obj)) {
        cJSON* msg = cJSON_GetObjectItem(err_obj, "message");
        cJSON* code_obj = cJSON_GetObjectItem(err_obj, "code");
        int err_code = (code_obj && cJSON_IsNumber(code_obj)) ? code_obj->valueint : 0;
        const char* err_str = (msg && cJSON_IsString(msg) && msg->valuestring) ? msg->valuestring : "API error";
        char* raw_err = cJSON_PrintUnformatted(err_obj);
        String details = raw_err ? String(raw_err) : String("");
        if (raw_err) cJSON_free(raw_err);

        if (!s_ws_session_error_reported) {
            s_ws_session_error_reported = true;
            PIX_REPORT_SESSION_ERROR("GeminiLive", err_code, String("Gemini Live API error: ") + err_str, details);
        }
        s_state = LIVE_ERROR;
        s_stop_requested = true;
    }

    cJSON_Delete(root);
}

// ============================================================================
// Core 0 Bidirectional WebSocket + Mic Task
// ============================================================================

static void ws_task_func(void* param) {
    WiFiClientSecure client;
    const char* host = "generativelanguage.googleapis.com";
    String path = "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=" + s_api_key;

    if (!ws_connect(client, host, 443, path)) {
        s_state = LIVE_ERROR;
        s_stop_requested = true;
        s_tasks_running = false;
        s_ws_task = nullptr;
        vTaskDelete(NULL);
        return;
    }

    // Build low-latency setup payload:
    // - thinkingBudget: 256 (lightweight reasoning budget for reliable first-turn tool routing)
    // - automaticActivityDetection tuned for fast turn-taking (silenceDurationMs: 320)
    // - transcriptions disabled to eliminate extra server ASR overhead
    cJSON* setup_root = cJSON_CreateObject();
    cJSON* setup = cJSON_AddObjectToObject(setup_root, "setup");
    cJSON_AddStringToObject(setup, "model", s_model.c_str());

    cJSON* gen_cfg = cJSON_AddObjectToObject(setup, "generationConfig");
    cJSON* mods = cJSON_AddArrayToObject(gen_cfg, "responseModalities");
    cJSON_AddItemToArray(mods, cJSON_CreateString("AUDIO"));

    if (s_voice.length() > 0) {
        cJSON* speech_cfg = cJSON_AddObjectToObject(gen_cfg, "speechConfig");
        cJSON* voice_cfg = cJSON_AddObjectToObject(speech_cfg, "voiceConfig");
        cJSON* prebuilt = cJSON_AddObjectToObject(voice_cfg, "prebuiltVoiceConfig");
        cJSON_AddStringToObject(prebuilt, "voiceName", s_voice.c_str());
    }

    cJSON* rt_cfg = cJSON_AddObjectToObject(setup, "realtimeInputConfig");
    cJSON* aad = cJSON_AddObjectToObject(rt_cfg, "automaticActivityDetection");
    cJSON_AddBoolToObject(aad, "disabled", false);
    cJSON_AddStringToObject(aad, "endOfSpeechSensitivity", "END_SENSITIVITY_HIGH");
    cJSON_AddNumberToObject(aad, "prefixPaddingMs", 120);
    cJSON_AddNumberToObject(aad, "silenceDurationMs", 320);

    // Inject current date/time and persistent memory (/setup/memory.txt) into systemInstruction on every conversation start
    String mem_text = read_memory();
    String full_instruction = s_system_instruction;
    if (full_instruction.length() > 0) {
        full_instruction += "\n\n";
    }
    if (webtime_is_synced()) {
        full_instruction += "[Current Date & Time]: ";
        full_instruction += webtime_get_formatted("%Y-%m-%d %H:%M:%S (%A)");
        full_instruction += "\n\n";
    }
    full_instruction += "[Persistent Memory (/setup/memory.txt)]:\n";
    full_instruction += (mem_text.length() > 0) ? mem_text : "(empty)";
    full_instruction += "\n";
    tool_registry_append_prompts(full_instruction);
    full_instruction += "\n[Error Reporting]: Whenever a tool response or user turn contains a [SYSTEM ERROR TRACE ...], "
                        "explain calmly and concisely to the user what failed and why (1-3 short spoken sentences, HAL-9000 style). "
                        "Do not read raw memory numbers, file paths, or line numbers aloud unless the user asks, and use the trace "
                        "details to answer follow-up debugging questions.";
    if (notifications_count() > 0) {
        full_instruction += "\n\n[Pending Notifications]:\n";
        full_instruction += read_notification();
        full_instruction += "\nMention these pending notifications to the user if appropriate.";
    }

    cJSON* sys_inst = cJSON_AddObjectToObject(setup, "systemInstruction");
    cJSON* parts = cJSON_AddArrayToObject(sys_inst, "parts");
    cJSON* p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "text", full_instruction.c_str());
    cJSON_AddItemToArray(parts, p);

    // Register all configured tool suites from unified ToolRegistry
    tool_registry_add_all_declarations(setup);

    cJSON* tools_arr = cJSON_GetObjectItem(setup, "tools");
    int tool_decl_count = 0;
    if (tools_arr && cJSON_IsArray(tools_arr)) {
        int tc = cJSON_GetArraySize(tools_arr);
        for (int i = 0; i < tc; ++i) {
            cJSON* t = cJSON_GetArrayItem(tools_arr, i);
            cJSON* fds = (t && cJSON_IsObject(t)) ? cJSON_GetObjectItem(t, "functionDeclarations") : nullptr;
            if (fds && cJSON_IsArray(fds)) tool_decl_count += cJSON_GetArraySize(fds);
        }
    }
    // Note: Do not mix server-side googleSearch with functionDeclarations on native-audio Live
    // endpoints, as combining them with AUDIO modality triggers WebSocket 1007 CONTENT_TYPE_AUDIO.
    if (tool_decl_count == 0) {
        if (!tools_arr) {
            tools_arr = cJSON_AddArrayToObject(setup, "tools");
        }
        cJSON* search_tool = cJSON_CreateObject();
        cJSON_AddObjectToObject(search_tool, "googleSearch");
        cJSON_AddItemToArray(tools_arr, search_tool);
    }

    char* setup_json = cJSON_PrintUnformatted(setup_root);
    cJSON_Delete(setup_root);
    if (setup_json) {
        size_t setup_len = strlen(setup_json);
        bool sent = ws_send_frame(client, 0x1, (const uint8_t*)setup_json, setup_len);
        PIX_LOGF("[GeminiLive] Setup sent (%u bytes, %d function tools, ok=%d)\n", (unsigned)setup_len, tool_decl_count, sent ? 1 : 0);
        cJSON_free(setup_json);
        if (!sent && !s_stop_requested) {
            s_ws_session_error_reported = true;
            PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Failed to transmit Gemini Live setup payload",
                                     "Payload size: " + String((unsigned)setup_len) + " bytes");
            s_state = LIVE_ERROR;
            s_stop_requested = true;
        }
    }

    size_t rx_accum_len = 0;
    uint8_t rx_msg_opcode = 0;
    size_t mic_accum_samples = 0;
    uint32_t setup_sent_ms = millis();
    bool was_muted = false;

    while (!s_stop_requested && client.connected()) {
        if (!s_setup_complete && (millis() - setup_sent_ms > 8000)) {
            s_ws_session_error_reported = true;
            PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Timed out waiting for Gemini Live setupComplete",
                                     "Model: " + s_model);
            s_state = LIVE_ERROR;
            break;
        }

        // 1. Drain incoming WebSocket frames
        int frame_guard = 0;
        while (client.available() >= 2 && frame_guard++ < 64) {
            uint8_t hdr[2];
            if (!ws_read_exact(client, hdr, 2, 150)) break;

            bool fin = (hdr[0] & 0x80) != 0;
            uint8_t opcode = hdr[0] & 0x0F;
            bool masked = (hdr[1] & 0x80) != 0;
            uint64_t payload_len = hdr[1] & 0x7F;

            if (payload_len == 126) {
                uint8_t ext[2];
                if (!ws_read_exact(client, ext, 2, 150)) break;
                payload_len = ((uint64_t)ext[0] << 8) | ext[1];
            } else if (payload_len == 127) {
                uint8_t ext[8];
                if (!ws_read_exact(client, ext, 8, 150)) break;
                payload_len = 0;
                for (int i = 0; i < 8; ++i) {
                    payload_len = (payload_len << 8) | ext[i];
                }
            }

            uint8_t mask[4] = {0};
            if (masked && !ws_read_exact(client, mask, 4, 150)) break;

            if (opcode >= 0x8) {
                uint8_t ctrl[128];
                size_t to_read = (payload_len < sizeof(ctrl) - 1) ? (size_t)payload_len : (sizeof(ctrl) - 1);
                if (to_read > 0 && !ws_read_exact(client, ctrl, to_read, 150)) break;
                if (masked) {
                    for (size_t i = 0; i < to_read; ++i) ctrl[i] ^= mask[i & 3];
                }
                if (opcode == 0x8) {
                    uint16_t close_code = (to_read >= 2) ? (((uint16_t)ctrl[0] << 8) | ctrl[1]) : 0;
                    ctrl[to_read] = '\0';
                    const char* close_reason = (to_read > 2) ? reinterpret_cast<const char*>(ctrl + 2) : "";
                    const char* hint = "";
                    if (close_code == 1007) {
                        hint = " [Invalid setup/payload schema]";
                    } else if (close_code == 1008) {
                        hint = " [Policy/auth or unsupported model/tool]";
                    } else if (close_code == 1011) {
                        hint = " [Gemini Live backend internal error — not an ESP32/tool error]";
                    }
                    PIX_LOGF("[GeminiLive] Server closed WebSocket (code=%u, reason=%s)%s\n", close_code, close_reason, hint);
                    if (close_code != 1000) {
                        if (!s_ws_session_error_reported) {
                            s_ws_session_error_reported = true;
                            String detail = String("Close code ") + String(close_code);
                            if (close_reason[0] != '\0') detail += String(": ") + close_reason;
                            if (hint[0] != '\0') detail += hint;
                            PIX_REPORT_SESSION_ERROR("GeminiLive", (int)close_code,
                                                     "Gemini Live WebSocket closed unexpectedly by server", detail);
                        }
                        s_state = LIVE_ERROR;
                    }
                    s_stop_requested = true;
                    break;
                } else if (opcode == 0x9) {
                    ws_send_frame(client, 0xA, ctrl, to_read);
                }
                continue;
            }

            if (opcode != 0x0) {
                rx_accum_len = 0;
                rx_msg_opcode = opcode;
            }

            if (rx_accum_len + payload_len >= WS_RX_BUF_SIZE) {
                rx_accum_len = 0;
                uint8_t trash[256];
                uint64_t rem = payload_len;
                while (rem > 0) {
                    size_t chunk = (rem > sizeof(trash)) ? sizeof(trash) : (size_t)rem;
                    if (!ws_read_exact(client, trash, chunk, 150)) break;
                    rem -= chunk;
                }
                continue;
            }

            if (payload_len > 0) {
                if (!ws_read_exact(client, s_ws_rx_buf + rx_accum_len, (size_t)payload_len, 800)) {
                    break;
                }
                if (masked) {
                    for (size_t i = 0; i < (size_t)payload_len; ++i) {
                        s_ws_rx_buf[rx_accum_len + i] ^= mask[i & 3];
                    }
                }
                rx_accum_len += (size_t)payload_len;
            }

            if (fin && (rx_msg_opcode == 0x1 || rx_msg_opcode == 0x2) && rx_accum_len > 0) {
                s_ws_rx_buf[rx_accum_len] = '\0';
                handle_gemini_message(client, (const char*)s_ws_rx_buf, rx_accum_len);
                rx_accum_len = 0;
            }
        }

        // 2. Drain completed async tool responses
        ToolCallResult* tool_res = nullptr;
        while (s_tool_resp_q && xQueueReceive(s_tool_resp_q, &tool_res, 0) == pdTRUE) {
            if (!tool_res) continue;
            if (tool_res->session_id != s_session_id) {
                if (tool_res->had_error && tool_res->trace_appendix.length() > 0) {
                    errors_requeue_unsent_trace(tool_res->trace_appendix, !gemini_live_is_active());
                }
                delete tool_res;
                continue;
            }
            if (s_pending_tool_calls > 0) {
                s_pending_tool_calls = s_pending_tool_calls - 1;
            }
            if (tool_res->stop_session) {
                ring_clear();
                s_ai_speaking = false;
                s_stop_requested = true;
                PIX_LOGLN("[GeminiLive] Image displayed — stopping session.");
            } else if (!is_call_cancelled(tool_res->call_id) && !s_stop_requested && client.connected()) {
                if (tool_res->had_error) {
                    activate_error_turn_tracking(false);
                }
                if (!send_single_tool_response(client, tool_res->call_id.c_str(), tool_res->fn_name.c_str(), tool_res->result.c_str())) {
                    if (tool_res->had_error && tool_res->trace_appendix.length() > 0) {
                        errors_requeue_unsent_trace(tool_res->trace_appendix, false);
                    }
                }
            } else if (tool_res->had_error && tool_res->trace_appendix.length() > 0) {
                errors_requeue_unsent_trace(tool_res->trace_appendix, false);
            }
            delete tool_res;
        }

        // 2b. Drain asynchronously injected background error prompts once setupComplete & idle between turns
        if (s_setup_complete && !s_stop_requested && client.connected() &&
            s_pending_tool_calls == 0 && !s_ai_speaking && s_error_inject_q != nullptr) {
            String* injected_prompt = nullptr;
            if (xQueueReceive(s_error_inject_q, &injected_prompt, 0) == pdTRUE && injected_prompt != nullptr) {
                activate_error_turn_tracking(false);
                if (!send_client_text_turn(client, *injected_prompt)) {
                    errors_requeue_unsent_trace(*injected_prompt, false);
                } else {
                    PIX_LOGLN("[GeminiLive] Injected async runtime error trace into active session");
                }
                delete injected_prompt;
            }
        }

        // 3. Capture & stream 16kHz PCM16 in 32ms packets (muted while AI speaks, tool calls run, or error speech starts)
        if (s_setup_complete && !s_stop_requested) {
            uint32_t now_ms = millis();
            if (s_error_waiting_first_audio && s_error_sent_ms != 0 && (now_ms - s_error_sent_ms > 6000)) {
                s_error_waiting_first_audio = false;
            }
            bool mic_muted = (s_pending_tool_calls > 0) || s_error_waiting_first_audio || s_ai_speaking || (s_ring_count > 0) ||
                             (s_last_spk_active_ms != 0 && (now_ms - s_last_spk_active_ms < ECHO_TAIL_COOLDOWN_MS));

            if (mic_muted != was_muted) {
                was_muted = mic_muted;
                mic_accum_samples = 0;
            }

            size_t read_count = 0;
            if (mic_muted) {
                // Non-blocking drain of I2S RX DMA while muted so we don't stall WebSocket RX
                mic_read(s_mic_accum_buf, MIC_CHUNK_SAMPLES, &read_count, 0);
                if (client.available() < 2) {
                    vTaskDelay(pdMS_TO_TICKS(1));
                }
            } else {
                size_t want = MIC_SEND_SAMPLES - mic_accum_samples;
                if (want > MIC_CHUNK_SAMPLES) want = MIC_CHUNK_SAMPLES;

                if (mic_read(s_mic_accum_buf + mic_accum_samples, want, &read_count, 25) && read_count > 0) {
                    mic_accum_samples += read_count;
                }

                if (mic_accum_samples >= MIC_SEND_SAMPLES) {
                    const char* prefix = "{\"realtimeInput\":{\"mediaChunks\":[{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
                    const char* suffix = "\"}]}}";
                    size_t prefix_len = strlen(prefix);
                    size_t suffix_len = strlen(suffix);

                    memcpy(s_ws_tx_buf, prefix, prefix_len);
                    size_t b64_len = 0;
                    int rc = mbedtls_base64_encode((unsigned char*)(s_ws_tx_buf + prefix_len), WS_AUDIO_TX_BUF_SIZE - prefix_len - suffix_len - 1, &b64_len,
                                                   (const unsigned char*)s_mic_accum_buf, mic_accum_samples * sizeof(int16_t));
                    if (rc == 0) {
                        memcpy(s_ws_tx_buf + prefix_len + b64_len, suffix, suffix_len);
                        ws_send_frame(client, 0x1, (const uint8_t*)s_ws_tx_buf, prefix_len + b64_len + suffix_len);
                    }
                    mic_accum_samples = 0;
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    if (!s_stop_requested && !client.connected() && !s_ws_session_error_reported) {
        s_ws_session_error_reported = true;
        String wifi_state = (WiFi.status() == WL_CONNECTED)
                                ? ("Wi-Fi connected, RSSI " + String(WiFi.RSSI()) + " dBm")
                                : String("Wi-Fi disconnected");
        PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Gemini Live WebSocket connection dropped unexpectedly", wifi_state);
        s_state = LIVE_ERROR;
    }

    if (client.connected()) {
        ws_send_frame(client, 0x8, nullptr, 0);
        client.stop();
    }

    // Drain any remaining injected error prompts back to the pending queue so nothing is lost on disconnect
    if (s_error_inject_q != nullptr) {
        String* leftover = nullptr;
        while (xQueueReceive(s_error_inject_q, &leftover, 0) == pdTRUE) {
            if (leftover) {
                errors_requeue_unsent_trace(*leftover, false);
                delete leftover;
            }
        }
    }

    // If user manually stopped the session while Pix was speaking a pending error, consider it acknowledged
    if (s_user_stop_requested && s_error_sent_from_pending && s_setup_complete) {
        errors_clear_pending();
    }

    ring_clear();
    image_tools_discard_pending();
    if (s_state != LIVE_ERROR) {
        s_state = LIVE_IDLE;
    }
    s_error_visual_active = false;
    s_error_awaiting_turn_complete = false;
    s_error_waiting_first_audio = false;
    s_error_turn_server_done = false;
    s_error_sent_from_pending = false;
    s_ai_speaking = false;
    s_setup_complete = false;
    s_tasks_running = false;
    s_ws_task = nullptr;
    vTaskDelete(NULL);
}

// ============================================================================
// Public API
// ============================================================================

bool gemini_live_init(const String& api_key, const String& model, const String& voice, const String& system_instruction) {
    s_api_key = api_key;
    s_api_key.trim();
    if (model.length() > 0) {
        s_model = model;
        s_model.trim();
    }
    s_voice = voice;
    s_voice.trim();
    s_system_instruction = system_instruction;

    if (!s_ws_rx_buf) s_ws_rx_buf = (uint8_t*)ps_malloc(WS_RX_BUF_SIZE);
    if (!s_ws_tx_buf) s_ws_tx_buf = (char*)ps_malloc(WS_AUDIO_TX_BUF_SIZE);
    if (!s_ws_mask_buf) s_ws_mask_buf = (uint8_t*)ps_malloc(WS_MASK_BUF_SIZE);
    if (!s_pcm_decode_buf) s_pcm_decode_buf = (int16_t*)ps_malloc(PCM_DECODE_BUF_SIZE);
    if (!s_pcm_resample_buf) s_pcm_resample_buf = (int16_t*)ps_malloc(PCM_DECODE_BUF_SIZE);
    if (!s_mic_accum_buf) s_mic_accum_buf = (int16_t*)ps_malloc(MIC_SEND_SAMPLES * sizeof(int16_t));
    if (!s_ring_buf) s_ring_buf = (int16_t*)ps_malloc(SPEAKER_RING_CAPACITY * sizeof(int16_t));

    if (!s_tool_req_q) s_tool_req_q = xQueueCreate(8, sizeof(ToolCallRequest*));
    if (!s_tool_resp_q) s_tool_resp_q = xQueueCreate(8, sizeof(ToolCallResult*));
    if (!s_error_inject_q) s_error_inject_q = xQueueCreate(4, sizeof(String*));
    if (!s_cancel_mux) s_cancel_mux = xSemaphoreCreateMutex();
    if (!s_tool_worker_task && s_tool_req_q && s_tool_resp_q) {
        xTaskCreatePinnedToCore(tool_worker_task_func, "tool_worker", 24576, NULL, 1, &s_tool_worker_task, 0);
    }

    if (!mic_is_initialized()) {
        mic_init(MIC_SAMPLE_RATE);
    }

    bool alloc_ok = s_ws_rx_buf && s_ws_tx_buf && s_ws_mask_buf && s_pcm_decode_buf && s_pcm_resample_buf && s_mic_accum_buf && s_ring_buf &&
                    s_tool_req_q && s_tool_resp_q && s_error_inject_q && s_tool_worker_task;

    Serial.printf("[GeminiLive] Initialized. Model: %s, Voice: %s, Buffers: %s\n", s_model.c_str(),
                  s_voice.length() > 0 ? s_voice.c_str() : "default", alloc_ok ? "OK" : "FAIL");

    return (s_api_key.length() > 0) && alloc_ok;
}

bool gemini_live_start() {
    if (s_tasks_running || s_state == LIVE_CONNECTING || s_state == LIVE_ACTIVE) {
        return false;
    }
    if (s_api_key.length() == 0) {
        s_state = LIVE_ERROR;
        PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Cannot start Gemini Live: GEMINI_API_KEY is empty",
                                 "Check /setup/setup.txt on microSD");
        return false;
    }

    ring_clear();
    clear_cancelled_ids();
    s_session_id = s_session_id + 1;
    s_pending_tool_calls = 0;
    if (s_tool_resp_q) {
        ToolCallResult* stale = nullptr;
        while (xQueueReceive(s_tool_resp_q, &stale, 0) == pdTRUE) {
            delete stale;
        }
    }
    s_stop_requested = false;
    s_user_stop_requested = false;
    s_setup_complete = false;
    s_ai_speaking = false;
    s_error_visual_active = false;
    s_error_awaiting_turn_complete = false;
    s_error_waiting_first_audio = false;
    s_error_turn_server_done = false;
    s_error_sent_from_pending = false;
    s_error_sent_ms = 0;
    s_ws_session_error_reported = false;
    s_last_spk_active_ms = 0;
    s_tasks_running = true;
    s_state = LIVE_CONNECTING;

    xTaskCreatePinnedToCore(speaker_task_func, "gemini_spk", 4096, NULL, 3, &s_speaker_task, 1);
    BaseType_t res = xTaskCreatePinnedToCore(ws_task_func, "gemini_ws", 20480, NULL, 2, &s_ws_task, 0);
    if (res != pdPASS) {
        s_stop_requested = true;
        s_tasks_running = false;
        s_state = LIVE_ERROR;
        PIX_REPORT_SESSION_ERROR("GeminiLive", 0, "Failed to allocate FreeRTOS task for Gemini Live WebSocket", "");
        return false;
    }
    return true;
}

void gemini_live_stop() {
    if (!s_tasks_running && s_state == LIVE_IDLE) {
        return;
    }
    s_user_stop_requested = true;
    s_stop_requested = true;
    ring_clear();
    audio_beep(1200, 25);
}

void gemini_live_toggle() {
    if (gemini_live_is_active()) {
        gemini_live_stop();
    } else {
        gemini_live_start();
    }
}

bool gemini_live_is_active() { return (s_state == LIVE_CONNECTING || s_state == LIVE_ACTIVE || s_tasks_running); }

bool gemini_live_is_ready() { return (s_state == LIVE_ACTIVE && s_setup_complete && !s_stop_requested); }

void gemini_live_notify_tool_error() {
    if (s_state == LIVE_ACTIVE && !s_stop_requested) {
        s_error_visual_active = true;
        s_error_sent_ms = millis();
    }
}

bool gemini_live_inject_error_prompt(const String& prompt) {
    if (!gemini_live_is_ready() || s_error_inject_q == nullptr || prompt.length() == 0) {
        return false;
    }
    String* copy = new String(prompt);
    if (xQueueSend(s_error_inject_q, &copy, 0) != pdTRUE) {
        delete copy;
        return false;
    }
    s_error_visual_active = true;
    s_error_sent_ms = millis();
    return true;
}

void gemini_live_update() {
    bool pressed = button_boot_is_pressed();
    if (pressed && !s_boot_btn_prev) {
        gemini_live_toggle();
    }
    s_boot_btn_prev = pressed;

    uint32_t now = millis();
    bool image_shown = ui_face_is_image_shown();
    bool speaking = (s_state == LIVE_ACTIVE) &&
                    (s_ai_speaking || (s_ring_count > 0) || (s_last_spk_active_ms != 0 && (now - s_last_spk_active_ms < ECHO_TAIL_COOLDOWN_MS)));
    ui_face_set_image_listening_border(image_shown && s_state == LIVE_ACTIVE && !speaking);

    switch (s_state) {
        case LIVE_CONNECTING:
            ui_face_set_state(UI_FACE_CONNECTING);
            ui_face_set_mouth_level(0.0f);
            break;

        case LIVE_ACTIVE: {
            if (s_error_visual_active) {
                bool timed_out = (s_error_sent_ms != 0) && (now - s_error_sent_ms > 25000) && !speaking && (s_pending_tool_calls == 0);
                if ((s_error_turn_server_done && !speaking) || timed_out) {
                    if (s_error_sent_from_pending) {
                        errors_clear_pending();
                        s_error_sent_from_pending = false;
                    }
                    s_error_visual_active = false;
                    s_error_awaiting_turn_complete = false;
                    s_error_waiting_first_audio = false;
                    s_error_turn_server_done = false;
                }
            }

            if (s_error_visual_active) {
                if (speaking) {
                    ui_face_set_state(UI_FACE_ERROR_SPEAKING);
                    ui_face_set_mouth_level(s_output_level);
                } else {
                    ui_face_set_state(UI_FACE_ERROR);
                    ui_face_set_mouth_level(0.0f);
                }
            } else if (speaking) {
                ui_face_set_state(UI_FACE_SPEAKING);
                ui_face_set_mouth_level(s_output_level);
            } else {
                ui_face_set_state(UI_FACE_LISTENING);
                ui_face_set_mouth_level(0.0f);
            }
            break;
        }

        case LIVE_ERROR:
        case LIVE_IDLE:
        default:
            if (errors_has_pending() || s_state == LIVE_ERROR) {
                ui_face_set_state(UI_FACE_ERROR);
            } else {
                ui_face_set_state(UI_FACE_IDLE);
            }
            ui_face_set_mouth_level(0.0f);
            break;
    }
}
