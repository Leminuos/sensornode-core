#pragma once

namespace sensornode::ota {

// Mọi lỗi otad báo ra. error_name() là chuỗi gửi cho client, xem docs/PROTOCOL.md.
enum class OtaError {
    none,
    invalid_json,
    missing_cmd,
    unknown_command,
    no_update_available,
    invalid_url,
    busy,
    reboot_pending,
    no_update_installed,
    already_rebooting,
    trial_boot,
    mqtt_unavailable,
    invalid_file,
    payload_too_large,
    invalid_version,
    invalid_size,
    invalid_sha256,
};

inline const char* error_name(OtaError error) {
    switch (error) {
    case OtaError::none:                return "";
    case OtaError::invalid_json:        return "invalid json";
    case OtaError::missing_cmd:         return "missing cmd";
    case OtaError::unknown_command:     return "unknown command";
    case OtaError::no_update_available: return "no update available";
    case OtaError::invalid_url:         return "invalid url";
    case OtaError::busy:                return "busy";
    case OtaError::reboot_pending:      return "reboot pending";
    case OtaError::no_update_installed: return "no update installed";
    case OtaError::already_rebooting:   return "already rebooting";
    case OtaError::trial_boot:          return "trial boot";
    case OtaError::mqtt_unavailable:    return "mqtt unavailable";
    case OtaError::invalid_file:        return "invalid file";
    case OtaError::payload_too_large:   return "payload too large";
    case OtaError::invalid_version:     return "invalid version";
    case OtaError::invalid_size:        return "invalid size";
    case OtaError::invalid_sha256:      return "invalid sha256";
    }
    return "unknown error";
}

} // namespace sensornode::ota
