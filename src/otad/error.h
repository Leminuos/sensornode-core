#pragma once

namespace sensornode::ota {

enum class OtaError {
    none,
    no_update,
    invalid_url,
    invalid_file,
    busy,
    reboot_pending,
    trial_boot,
    nothing_installed,
    already_rebooting,
};

inline const char* error_code(OtaError error) {
    switch (error) {
    case OtaError::none:              return "";
    case OtaError::no_update:         return "no_update";
    case OtaError::invalid_url:       return "invalid_params";
    case OtaError::invalid_file:      return "invalid_params";
    case OtaError::busy:              return "busy";
    case OtaError::reboot_pending:    return "reboot_pending";
    case OtaError::trial_boot:        return "trial_boot";
    case OtaError::nothing_installed: return "nothing_installed";
    case OtaError::already_rebooting: return "already_rebooting";
    }
    return "internal_error";
}

} // namespace sensornode::ota
