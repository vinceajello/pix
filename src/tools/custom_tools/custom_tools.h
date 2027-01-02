#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define CUSTOM_TOOLS_DIR_PATH "/custom_tools"
#define CUSTOM_DATA_DIR_PATH  "/custom_data"
#define CUSTOM_TOOLS_MAX_COUNT 24

/**
 * @brief Initialize the on-device Custom Tools subsystem:
 *        - Ensures /custom_tools and /custom_data exist on the microSD card
 *        - Scans and loads up to 24 saved custom tool manifests from /custom_tools/<name>/
 *        - Configures optional GEMINI_DEV_MODEL for create_tool / edit_tool
 *        - Registers the custom_tools suite (management tools + dynamic native tools)
 *
 * @param api_key    Google Gemini API key (from setup.txt).
 * @param dev_model  Optional Gemini development model name (GEMINI_DEV_MODEL from setup.txt).
 * @return true if SD storage and custom tool registry initialized cleanly.
 */
bool custom_tools_init(const String& api_key, const String& dev_model);

/**
 * @brief Return true if GEMINI_DEV_MODEL and GEMINI_API_KEY are configured (enables create_tool / edit_tool).
 */
bool custom_tools_dev_is_configured();

/**
 * @brief Return the number of currently installed custom tools in /custom_tools/.
 */
size_t custom_tools_count();

/**
 * @brief Add functionDeclarations for management tools, run_custom_tool, and all
 *        saved custom tools to a Gemini Live setup JSON object.
 */
void custom_tools_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute either a custom-tool management function or an installed custom Lua tool.
 */
String custom_tools_execute(const char* fn_name, cJSON* args);
