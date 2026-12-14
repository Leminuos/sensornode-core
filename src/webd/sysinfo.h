#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace sensornode::web {

inline std::int64_t wall_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Đọc thông tin của board và hệ điều hành
class SystemInfo {
public:
    static std::string    read_build();         // "dev" hoặc "product", theo ID trong /etc/os-release
    static nlohmann::json read_device();        // board, kernel, màn hình
    static std::int64_t   boot_time_ms();       // thời điểm boot theo đồng hồ thực
    static nlohmann::json read_resources();     // RAM và phân vùng /data
    static nlohmann::json read_network();       // ethernet và wifi
    static nlohmann::json read_time();          // đã đồng bộ NTP chưa

private:
    inline static const std::string kFbDir     = "/sys/class/graphics/fb0";
    inline static const std::string kEthIface  = "eth0";
    inline static const std::string kWifiIface = "wlan0";

    static std::string              read_line(const std::string& path);
    static bool                     exists(const std::string& path);
    static std::int64_t             mtime_ms(const std::string& path);
    static std::string              os_release_value(const std::string& path, const std::string& key);
    static std::vector<std::string> ipv4_addrs(const std::string& iface);
    static nlohmann::json           default_gateway(const std::string& iface);
    static bool                     link_up(const std::string& iface);
    static std::string              ntp_server();
};

} // namespace sensornode::web
