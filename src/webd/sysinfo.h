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

std::string read_build();

nlohmann::json read_device();

std::int64_t boot_time_ms();

nlohmann::json read_resources();

nlohmann::json read_network();

nlohmann::json read_time();

} // namespace sensornode::web
