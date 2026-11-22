#pragma once

namespace sensornode::power {

enum class PowerError {
    none,
    invalid_json,
    missing_cmd,
    unknown_command,
    already_rebooting,
    reboot_failed,
};

inline const char* error_name(PowerError error) {
    switch (error) {
    case PowerError::none:              return "";
    case PowerError::invalid_json:      return "invalid json";
    case PowerError::missing_cmd:       return "missing cmd";
    case PowerError::unknown_command:   return "unknown command";
    case PowerError::already_rebooting: return "already rebooting";
    case PowerError::reboot_failed:     return "reboot failed";
    }
    return "unknown error";
}

} // namespace sensornode::power
