#include "ssd.h"

#include <SD_MMC.h>

static bool ssd_initialized = false;

static bool parse_setup_line(String line, String& key, String& value) {
    line.trim();
    if (line.length() == 0 || line.startsWith("#") || line.startsWith(";") || line.startsWith("//")) {
        return false;
    }

    int sep = line.indexOf('=');
    if (sep <= 0) {
        return false;
    }

    key = line.substring(0, sep);
    key.trim();
    if (key.length() == 0) {
        return false;
    }

    value = line.substring(sep + 1);
    value.trim();

    if (value.length() >= 2) {
        char first = value.charAt(0);
        char last = value.charAt(value.length() - 1);
        if ((first == '"' && last == '"') || (first == '\'' && last == '\'')) {
            value = value.substring(1, value.length() - 1);
        }
    }

    return true;
}

bool ssd_init() {
    if (ssd_initialized) {
        return true;
    }

    if (!SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN)) {
        Serial.println("[SSD] Failed to configure SD_MMC pins.");
        return false;
    }

    if (!SD_MMC.begin("/sdcard", true)) {
        Serial.println("[SSD] SD_MMC mount failed!");
        return false;
    }

    if (SD_MMC.cardType() == CARD_NONE) {
        Serial.println("[SSD] No SD card detected.");
        SD_MMC.end();
        return false;
    }

    ssd_initialized = true;
    Serial.printf("[SSD] SD card initialized (size: %llu MB).\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
    return true;
}

bool ssd_read_setup_variables(std::map<String, String>& variables, const char* path) {
    variables.clear();

    if (!path || path[0] == '\0') {
        Serial.println("[SSD] Invalid setup file path.");
        return false;
    }

    if (!ssd_init()) {
        return false;
    }

    File file = SD_MMC.open(path, FILE_READ);
    if (!file || file.isDirectory()) {
        Serial.printf("[SSD] Failed to open setup file: %s\n", path);
        if (file) {
            file.close();
        }
        return false;
    }

    bool first_line = true;
    while (file.available()) {
        String line = file.readStringUntil('\n');
        if (first_line) {
            first_line = false;
            if (line.startsWith("\xEF\xBB\xBF")) {
                line.remove(0, 3);
            }
        }

        String key;
        String value;
        if (parse_setup_line(line, key, value)) {
            variables[key] = value;
        }
    }

    file.close();
    Serial.printf("[SSD] Loaded %u setup variable(s) from %s.\n", static_cast<unsigned int>(variables.size()), path);
    return true;
}

String ssd_read_setup_variable(const char* key, const String& default_value, const char* path) {
    if (!key || key[0] == '\0') {
        return default_value;
    }

    std::map<String, String> variables;
    if (!ssd_read_setup_variables(variables, path)) {
        return default_value;
    }

    auto it = variables.find(String(key));
    return (it != variables.end()) ? it->second : default_value;
}

bool ssd_is_protected_config_key(const String& key) {
    String upper = key;
    upper.trim();
    upper.toUpperCase();
    if (upper.length() == 0) return true;

    static const char* const kProtectedKeys[] = {
        "SSID",
        "PASSWORD",
        "WIFI_SSID",
        "WIFI_PASSWORD",
        "GEMINI_API_KEY",
        "GEMINI_LIVE_MODEL",
        "GEMINI_LIVE_VOICE",
        "GEMINI_IMAGE_MODEL",
        "GEMINI_DEV_MODEL",
        "GMAIL_EMAIL",
        "GMAIL_APP_PASSWORD",
        "GCAL_CLIENT_ID",
        "GCAL_CLIENT_SECRET",
        "GCAL_REFRESH_TOKEN",
        "GCAL_CALENDAR_ID",
        "SFTP_USERNAME",
        "SFTP_PASSWORD",
        nullptr
    };

    for (size_t i = 0; kProtectedKeys[i] != nullptr; ++i) {
        if (upper == kProtectedKeys[i]) {
            return true;
        }
    }
    return false;
}

String ssd_get_safe_custom_config(const String& key, const String& default_value) {
    String trimmed = key;
    trimmed.trim();
    if (trimmed.length() == 0 || ssd_is_protected_config_key(trimmed)) {
        return default_value;
    }

    std::map<String, String> variables;
    if (!ssd_read_setup_variables(variables, SSD_SETUP_FILE_PATH)) {
        return default_value;
    }

    auto it = variables.find(trimmed);
    if (it != variables.end()) {
        return it->second;
    }
    // Fallback case-insensitive match for user convenience
    String target_upper = trimmed;
    target_upper.toUpperCase();
    for (const auto& entry : variables) {
        String k = entry.first;
        k.toUpperCase();
        if (k == target_upper && !ssd_is_protected_config_key(entry.first)) {
            return entry.second;
        }
    }
    return default_value;
}
