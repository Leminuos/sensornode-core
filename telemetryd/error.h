#pragma once

namespace sensornode::telemetry {

enum class TelemetryError {
    none,
    invalid_json,
    missing_cmd,
    unknown_command,
    no_sample_yet,
    invalid_interval,
    invalid_broker,
    busy,
    timeout,
    mqtt_failed,
};

inline const char* error_name(TelemetryError error) {
    switch (error) {
    case TelemetryError::none:             return "";
    case TelemetryError::invalid_json:     return "invalid json";
    case TelemetryError::missing_cmd:      return "missing cmd";
    case TelemetryError::unknown_command:  return "unknown command";
    case TelemetryError::no_sample_yet:    return "no sample yet";
    case TelemetryError::invalid_interval: return "invalid interval";
    case TelemetryError::invalid_broker:   return "invalid broker";
    case TelemetryError::busy:             return "busy";
    case TelemetryError::timeout:          return "timeout";
    case TelemetryError::mqtt_failed:      return "mqtt failed";
    }
    return "unknown error";
}

} // namespace sensornode::telemetry
