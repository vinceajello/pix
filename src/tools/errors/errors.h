#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define ERRORS_DIR_PATH "/errors"
#define ERRORS_MAX_SAVED_FILES 50

/**
 * @brief Initialize the error handling subsystem:
 *        - Allocates the PSRAM circular log buffer and hooks ESP-IDF log output
 *        - Ensures /errors directory exists on the microSD card and prunes beyond 50 files
 *        - Starts clean on boot (no active red-eyes state from previous power cycles)
 *        - Registers the "errors" tool suite (read_error, remove_error, clear_errors)
 *
 * @return true if SD storage and tool suite initialized cleanly.
 */
bool errors_init();

/**
 * @brief Thread-safe printf logger that mirrors output to Serial and stores
 *        timestamped lines in the PSRAM circular diagnostic log buffer.
 */
void errors_log_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

#define PIX_LOGF(...) errors_log_printf(__VA_ARGS__)
#define PIX_LOGLN(msg) errors_log_printf("%s\n", (msg))

/**
 * @brief Scope helpers used by the async tool worker around tool_registry_execute().
 *        Errors reported on the tool worker task during an active tool call are attached
 *        directly to the toolResponse rather than playing an idle beep.
 */
void errors_begin_tool_context();
bool errors_tool_context_had_error();
bool errors_end_tool_context(String& out_trace_appendix);

/**
 * @brief Re-queue a formatted error trace block for the next BOOT session if the
 *        active WebSocket session dropped before a toolResponse could be delivered.
 */
void errors_requeue_unsent_trace(const String& trace_block, bool play_beep = true);

/**
 * @brief Capture a rich diagnostic trace, persist /errors/err_<N>.json to SD,
 *        hide any image overlay / cyan tool icon, and route the error to Gemini Live
 *        (immediately if active, or queued with red eyes + alert beep if idle).
 *
 * @param module           Subsystem tag (e.g. "Calendar", "Email", "Images", "GeminiLive").
 * @param file             Source file (__FILE__).
 * @param line             Source line (__LINE__).
 * @param func             Function name (__func__).
 * @param code             Numeric status/error code (HTTP status, WS close code, etc.; 0 if N/A).
 * @param message          Short human-readable summary of the failure.
 * @param details          Optional extended diagnostic details (endpoint, response body, etc.).
 * @param force_idle_queue If true, always queue for the next BOOT press (used when Gemini Live WS itself fails).
 * @return Assigned error_id (e.g. "err_1").
 */
String errors_report(const char* module,
                     const char* file,
                     int line,
                     const char* func,
                     int code,
                     const String& message,
                     const String& details = "",
                     bool force_idle_queue = false);

#define PIX_REPORT_ERROR(module, code, msg, details) \
    errors_report((module), __FILE__, __LINE__, __func__, (code), (msg), (details), false)

#define PIX_REPORT_SESSION_ERROR(module, code, msg, details) \
    errors_report((module), __FILE__, __LINE__, __func__, (code), (msg), (details), true)

/**
 * @brief Check whether one or more unreported errors are queued waiting for BOOT.
 */
bool errors_has_pending();

/**
 * @brief Build the clientContent prompt containing all queued error traces so Pix
 *        immediately speaks first upon Gemini Live connection.
 *        Does not clear the queue yet (call errors_clear_pending() once spoken).
 */
String errors_build_pending_prompt();

/**
 * @brief Clear queued pending errors once Pix finishes speaking about them.
 */
void errors_clear_pending();

/**
 * @brief Return the number of saved error files currently in /errors.
 */
int errors_count();

/**
 * @brief Read saved errors from /errors.
 *        If error_id is empty, returns a summary list of saved errors.
 *        If error_id is provided (e.g. "err_1"), returns the full diagnostic trace.
 */
String read_error(const String& error_id = "");

/**
 * @brief Remove a single saved error file by its error_id (e.g. "err_1").
 */
bool remove_error(const String& error_id);

/**
 * @brief Remove all saved error files in /errors.
 * @return Number of error files deleted.
 */
int clear_errors();

/**
 * @brief Attach Gemini Live functionDeclarations for read_error, remove_error, and clear_errors.
 */
void errors_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute an errors tool call by name and JSON arguments.
 */
String errors_execute(const char* name, cJSON* args);
