#pragma once

#include "common/timer.h"
#include "common/wpa_client.h"
#include "webd/error.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <string>

namespace sensornode::web {

class Wifi {
public:
    using Done   = std::function<void(const nlohmann::json& result, WebError error)>;
    using Status = std::function<void(const nlohmann::json& status)>;

    Wifi(EventLoop& loop, std::string ctrl_path, std::string local_dir);

    void start() { wpa_.start(); } // kết nối tới wpa_supplicant
    bool available() const noexcept { return wpa_.up(); }

    void status(Status cb);

    void scan(Done cb);
    void connect(const std::string& ssid, const std::string& psk, bool hidden, Done cb);
    void forget(Done cb);

private:
    void wait_event(std::function<bool(const std::string&)> match, std::chrono::milliseconds timeout,
                    std::function<void(const std::string& event)> cb);
    void stop_wait();
    void finish(const nlohmann::json& result = nlohmann::json::object(), WebError error = WebError::none);
    void read_scan_results();
    void select(int id, bool added);
    void restore_others(int id, bool added, WebError error);

    WpaClient   wpa_;           // kênh nói chuyện với wpa_supplicant
    Timer       wait_timer_;    // timeout cho wait_event
    bool        busy_ = false;  // đang có scan/connect/forget
    Done        done_;          // callback của thao tác đang chạy
    std::function<bool(const std::string&)>        wait_match_;
    std::function<void(const std::string& event)>  wait_cb_;
    std::string current_ssid_;  // SSID đang kết nối
};

} // namespace sensornode::web
