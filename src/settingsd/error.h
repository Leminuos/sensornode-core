#pragma once

namespace sensornode::settings {

enum class SettingsError {
    none,
    invalid_json,
    missing_cmd,
    unknown_command,
    unknown_key,
    invalid_value,
    save_failed,
};

inline const char* error_name(SettingsError error) {
    switch (error) {
    case SettingsError::none:            return "";
    case SettingsError::invalid_json:    return "invalid json";
    case SettingsError::missing_cmd:     return "missing cmd";
    case SettingsError::unknown_command: return "unknown command";
    case SettingsError::unknown_key:     return "unknown key";
    case SettingsError::invalid_value:   return "invalid value";
    case SettingsError::save_failed:     return "save failed";
    }
    return "unknown error";
}

} // namespace sensornode::settings
