#pragma once

#include <cstdlib>
#include <string>

namespace sensornode {

constexpr const char* kTelemetrySocket = "telemetry.sock";
constexpr const char* kSettingsSocket  = "settings.sock";
constexpr const char* kOtaSocket       = "ota.sock";
constexpr const char* kPowerSocket     = "power.sock";

static inline std::string run_dir() {
    const char* dir = std::getenv("SENSORNODE_RUN_DIR");
    return dir && *dir ? dir : "/run/sensornode";
}

static inline std::string socket_path(const char* name) {
    return run_dir() + "/" + name;
}

} // namespace sensornode
