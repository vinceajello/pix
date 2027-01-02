#pragma once

#include <Arduino.h>
#include <cJSON.h>
#include <cstddef>
#include <cstdint>

struct lua_State;

struct LuaSdkContext {
    String tool_name;
    bool dry_run = false;
    uint32_t deadline_ms = 0;
    uint32_t audio_ms_used = 0;
    uint16_t* canvas_buf = nullptr;
};

/**
 * @brief Register the full `pix.*` host SDK and safe `print` logger into a Lua 5.4 VM.
 *        Stores ctx in the Lua registry so all C callbacks enforce tool sandboxing,
 *        dry-run protection, and remaining execution deadline.
 */
void lua_pix_sdk_register(lua_State* L, LuaSdkContext* ctx);

/**
 * @brief Free any temporary PSRAM buffers (such as the 368x448 RGB565 screen canvas)
 *        allocated by `pix.screen` during a script invocation.
 */
void lua_pix_sdk_cleanup(LuaSdkContext& ctx);

/**
 * @brief Push a cJSON value (object, array, string, number, bool, null) onto the Lua stack.
 */
void lua_pix_push_cjson(lua_State* L, const cJSON* item, int depth = 0);

/**
 * @brief Convert the Lua value at stack index `idx` into a newly allocated cJSON node.
 *        Caller owns the returned cJSON* and must free it with cJSON_Delete().
 */
cJSON* lua_pix_to_cjson(lua_State* L, int idx, int depth = 0);
