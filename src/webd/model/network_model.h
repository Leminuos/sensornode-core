#pragma once

#include "common/core/timer.h"
#include "webd/wifi.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <utility>

namespace sensornode::web {

class NetworkModel {
public:
    using ChangeHandler = std::function<void(const std::string& event, const nlohmann::json& data)>;

    explicit NetworkModel(Wifi& wifi);

    NetworkModel(const NetworkModel&) = delete;
    NetworkModel& operator=(const NetworkModel&) = delete;

    void on_change(ChangeHandler handler) { on_change_ = std::move(handler); }
    void start();
    void poll();

    const nlohmann::json& network() const noexcept { return network_; }
    const nlohmann::json& time() const noexcept { return time_; }
    bool has_wifi() const;  // board có interface Wi-Fi

private:
    void publish_network(nlohmann::json network);

    Wifi&          wifi_;
    ChangeHandler  on_change_;
    Timer          poll_timer_;
    nlohmann::json network_;  // ethernet và wifi: link, IP, SSID...
    nlohmann::json time_;     // giờ hệ thống, đã đồng bộ NTP chưa
};

} // namespace sensornode::web
