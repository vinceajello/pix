#pragma once

#include <Arduino.h>
#include <cJSON.h>
#include <cstddef>
#include <cstdint>

static const size_t LUA_SANDBOX_MAX_PSRAM_BYTES = 512 * 1024;  // 512 KB PSRAM hard limit per call
static const uint32_t LUA_SANDBOX_TIMEOUT_MS = 15000;          // 15 second wall-clock timeout per call
static const uint32_t LUA_SANDBOX_DRYRUN_TIMEOUT_MS = 2000;    // 2 second cap for top-level load validation

/**
 * @brief Side-effect-free validation of a custom Lua 5.4 tool script:
 *        1. Compiles bytecode via luaL_loadbufferx (catches all syntax errors with line numbers)
 *        2. Executes top-level chunk in a 512 KB PSRAM VM with `pix.*` side effects blocked
 *        3. Verifies global `function execute(args)` is defined
 *
 * @param lua_code  Lua 5.4 source code to validate.
 * @param out_error Detailed compiler/runtime error message if validation fails.
 * @return true if valid and ready to persist.
 */
bool lua_sandbox_validate(const String& lua_code, String& out_error);

/**
 * @brief Execute `execute(args)` inside a fresh, isolated 512 KB PSRAM Lua 5.4 VM
 *        with a 15-second instruction-count watchdog and full `pix.*` SDK access.
 *
 * @param tool_name      Sanitized custom tool identifier (scopes pix.store & pix.fs).
 * @param lua_code       Lua 5.4 source code.
 * @param args_json      JSON object of arguments passed by Gemini Live (may be nullptr).
 * @param out_result     Formatted string result returned to Gemini Live.
 * @param out_traceback  Full Lua stack traceback if execution fails or times out.
 * @return true if execution succeeded, false on Lua runtime error / timeout / OOM.
 */
bool lua_sandbox_execute(const String& tool_name,
                         const String& lua_code,
                         const cJSON* args_json,
                         String& out_result,
                         String& out_traceback);
