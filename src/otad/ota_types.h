#pragma once

#include "otad/error.h"

#include <cstdint>
#include <functional>
#include <string>

namespace sensornode::ota {

enum class OtaState {
    idle,
    downloading,
    download_failed,
    installing,
    install_failed,
    installed,
    rebooting
};

const char* state_name(OtaState state);

enum class EventType {
    install,
    reboot,
    download_progress,
    install_progress,
    install_ok,
    install_failed,
    reboot_failed,
};

struct Event {
    EventType   type;
    int         percent = 0;
    std::string url     = {};
    std::string error   = {};
};

using EventHandler = std::function<void(const Event&)>;

struct Manifest {
    std::string   version;
    std::string   url;
    std::uint64_t size = 0;
    std::string   sha256;

    bool operator==(const Manifest& o) const {
        return version == o.version && url == o.url && size == o.size && sha256 == o.sha256;
    }
};

} // namespace sensornode::ota
