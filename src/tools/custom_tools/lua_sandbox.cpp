#include "lua_sandbox.h"

#include <esp_heap_caps.h>
#include <lua/lua.hpp>

#include <cmath>
#include <cstring>

#include "lua_pix_sdk.h"

namespace {

static char kQuotaRegistryKey = 0;

struct LuaVmQuota {
    size_t used_bytes = 0;
    size_t max_bytes = LUA_SANDBOX_MAX_PSRAM_BYTES;
    uint32_t deadline_ms = 0;
    bool timed_out = false;
    bool oom_hit = false;
};

static void* psram_lua_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
    auto* quota = static_cast<LuaVmQuota*>(ud);
    if (!quota) return nullptr;

    if (nsize == 0) {
        if (ptr != nullptr) {
            if (quota->used_bytes >= osize) {
                quota->used_bytes -= osize;
            } else {
                quota->used_bytes = 0;
            }
            heap_caps_free(ptr);
        }
        return nullptr;
    }

    // Per Lua 5.4 manual: when ptr == nullptr, osize is an object type tag, NOT bytes.
    size_t old_bytes = (ptr != nullptr) ? osize : 0;
    if (nsize > old_bytes) {
        size_t delta = nsize - old_bytes;
        if (quota->used_bytes + delta > quota->max_bytes) {
            quota->oom_hit = true;
            return nullptr;
        }
    }

    void* next_ptr = heap_caps_realloc(ptr, nsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (next_ptr == nullptr) {
        quota->oom_hit = true;
        return nullptr;
    }

    quota->used_bytes = quota->used_bytes - old_bytes + nsize;
    return next_ptr;
}

static void instruction_timeout_hook(lua_State* L, lua_Debug* /*ar*/) {
    lua_pushlightuserdata(L, &kQuotaRegistryKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* quota = static_cast<LuaVmQuota*>(lua_touserdata(L, -1));
    lua_pop(L, 1);

    if (quota && quota->deadline_ms != 0) {
        if (static_cast<int32_t>(millis() - quota->deadline_ms) >= 0) {
            quota->timed_out = true;
            luaL_error(L, "Script execution timed out (exceeded time limit)");
        }
    }
}

static void open_safe_stdlibs(lua_State* L) {
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);

    // Remove filesystem / GC manipulation functions from base environment
    const char* const kBlockedGlobals[] = {"dofile", "loadfile", "collectgarbage", nullptr};
    for (size_t i = 0; kBlockedGlobals[i] != nullptr; ++i) {
        lua_pushnil(L);
        lua_setglobal(L, kBlockedGlobals[i]);
    }

    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
    lua_pop(L, 1);
}

static int traceback_msgh(lua_State* L) {
    const char* msg = lua_tostring(L, 1);
    if (msg) {
        luaL_traceback(L, L, msg, 1);
    } else {
        lua_pushliteral(L, "(non-string Lua error)");
    }
    return 1;
}

static lua_State* create_sandboxed_vm(LuaVmQuota& quota, LuaSdkContext& sdk_ctx, uint32_t timeout_ms) {
    quota.used_bytes = 0;
    quota.max_bytes = LUA_SANDBOX_MAX_PSRAM_BYTES;
    quota.deadline_ms = millis() + timeout_ms;
    quota.timed_out = false;
    quota.oom_hit = false;

    sdk_ctx.deadline_ms = quota.deadline_ms;

    lua_State* L = lua_newstate(psram_lua_alloc, &quota);
    if (!L) return nullptr;

    lua_pushlightuserdata(L, &kQuotaRegistryKey);
    lua_pushlightuserdata(L, &quota);
    lua_rawset(L, LUA_REGISTRYINDEX);

    open_safe_stdlibs(L);
    lua_pix_sdk_register(L, &sdk_ctx);

    // Check wall-clock deadline every 4096 VM instructions
    lua_sethook(L, instruction_timeout_hook, LUA_MASKCOUNT, 4096);
    return L;
}

static String lua_value_to_result_string(lua_State* L, int idx) {
    int t = lua_type(L, idx);
    switch (t) {
        case LUA_TNIL:
        case LUA_TNONE:
            return "OK";
        case LUA_TBOOLEAN:
            return lua_toboolean(L, idx) ? "true" : "false";
        case LUA_TNUMBER:
            if (lua_isinteger(L, idx)) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(lua_tointeger(L, idx)));
                return String(buf);
            } else {
                char buf[48];
                snprintf(buf, sizeof(buf), "%.6g", static_cast<double>(lua_tonumber(L, idx)));
                return String(buf);
            }
        case LUA_TSTRING: {
            size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);
            if (!s || len == 0) return "";
            if (len > 16384) len = 16384;
            String out;
            out.reserve(len + 1);
            out.concat(s, static_cast<unsigned int>(len));
            return out;
        }
        case LUA_TTABLE: {
            cJSON* json = lua_pix_to_cjson(L, idx);
            if (!json) return "{}";
            char* printed = cJSON_PrintUnformatted(json);
            cJSON_Delete(json);
            if (!printed) return "{}";
            String out(printed);
            cJSON_free(printed);
            if (out.length() > 16384) {
                out = out.substring(0, 16384) + "...(truncated)";
            }
            return out;
        }
        default:
            return "OK";
    }
}

}  // namespace

bool lua_sandbox_validate(const String& lua_code, String& out_error) {
    out_error = "";
    if (lua_code.length() == 0) {
        out_error = "Lua code is empty.";
        return false;
    }

    LuaVmQuota quota;
    LuaSdkContext sdk_ctx;
    sdk_ctx.tool_name = "_validate";
    sdk_ctx.dry_run = true;

    lua_State* L = create_sandboxed_vm(quota, sdk_ctx, LUA_SANDBOX_DRYRUN_TIMEOUT_MS);
    if (!L) {
        out_error = "Failed to allocate PSRAM Lua 5.4 VM for validation.";
        return false;
    }

    lua_pushcfunction(L, traceback_msgh);
    int msgh_idx = lua_gettop(L);

    // Only allow text mode ("t") to block raw precompiled bytecode injection
    int load_rc = luaL_loadbufferx(L, lua_code.c_str(), lua_code.length(), "=tool.lua", "t");
    if (load_rc != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        out_error = String("Lua syntax error: ") + (err ? err : "compile failed");
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    int call_rc = lua_pcall(L, 0, 0, msgh_idx);
    if (call_rc != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        out_error = String("Lua top-level load error: ") + (err ? err : "runtime error during module load");
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    lua_getglobal(L, "execute");
    if (!lua_isfunction(L, -1)) {
        out_error = "Missing required global function `function execute(args) ... end` in tool.lua.";
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    lua_close(L);
    lua_pix_sdk_cleanup(sdk_ctx);
    return true;
}

bool lua_sandbox_execute(const String& tool_name,
                         const String& lua_code,
                         const cJSON* args_json,
                         String& out_result,
                         String& out_traceback) {
    out_result = "";
    out_traceback = "";

    LuaVmQuota quota;
    LuaSdkContext sdk_ctx;
    sdk_ctx.tool_name = tool_name;
    sdk_ctx.dry_run = false;

    lua_State* L = create_sandboxed_vm(quota, sdk_ctx, LUA_SANDBOX_TIMEOUT_MS);
    if (!L) {
        out_traceback = "Failed to allocate 512 KB PSRAM Lua 5.4 VM.";
        return false;
    }

    lua_pushcfunction(L, traceback_msgh);
    int msgh_idx = lua_gettop(L);

    int load_rc = luaL_loadbufferx(L, lua_code.c_str(), lua_code.length(), ("=" + tool_name + ".lua").c_str(), "t");
    if (load_rc != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        out_traceback = String("Lua compile error: ") + (err ? err : "invalid syntax");
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    if (lua_pcall(L, 0, 0, msgh_idx) != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        out_traceback = String(err ? err : "Lua top-level initialization error");
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    lua_getglobal(L, "execute");
    if (!lua_isfunction(L, -1)) {
        out_traceback = "Custom tool is missing global `function execute(args)`.";
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    if (args_json && cJSON_IsObject(args_json)) {
        lua_pix_push_cjson(L, args_json, 0);
    } else {
        lua_newtable(L);
    }

    int exec_rc = lua_pcall(L, 1, 1, msgh_idx);
    if (exec_rc != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        if (quota.timed_out) {
            out_traceback = String("Timeout after ") + String(LUA_SANDBOX_TIMEOUT_MS) + " ms:\n" + (err ? err : "");
        } else if (quota.oom_hit || exec_rc == LUA_ERRMEM) {
            out_traceback = String("Exceeded 512 KB PSRAM sandbox limit:\n") + (err ? err : "out of memory");
        } else {
            out_traceback = String(err ? err : "Lua runtime error");
        }
        lua_close(L);
        lua_pix_sdk_cleanup(sdk_ctx);
        return false;
    }

    out_result = lua_value_to_result_string(L, -1);
    lua_close(L);
    lua_pix_sdk_cleanup(sdk_ctx);
    return true;
}
