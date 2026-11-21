#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <string>

namespace sensornode::web {

inline std::int64_t wall_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

struct SysPaths {
    std::string fb_dir     = "/sys/class/graphics/fb0";
    std::string os_release = "/etc/os-release";
    std::string model      = "/proc/device-tree/model";
    std::string data_dir   = "/data";
    std::string eth_iface  = "eth0";
    std::string wifi_iface = "wlan0";
};

std::string read_build(const SysPaths& paths);

nlohmann::json read_device(const SysPaths& paths);

std::int64_t boot_time_ms();

nlohmann::json read_resources(const SysPaths& paths);

nlohmann::json read_network(const SysPaths& paths);

nlohmann::json read_time();

} // namespace sensornode::web
