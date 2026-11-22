#pragma once

#include "common/core/timer.h"
#include "common/wpa/wpa_client.h"
#include "webd/error.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <string>

namespace sensornode::web {

class Wifi {
public:
    using ResultHandler = std::function<void(const nlohmann::json& result, WebError error)>;
    using StatusHandler = std::function<void(const nlohmann::json& status)>;

    Wifi(EventLoop& loop, std::string ctrl_path, std::string local_dir);

    void start() { wpa_.start(); } // kết nối tới wpa_supplicant
    bool available() const noexcept { return wpa_.up(); }

    void status(StatusHandler on_status);

    void scan(ResultHandler on_result);
    void connect(const std::string& ssid, const std::string& psk, bool hidden, ResultHandler on_result);
    void forget(ResultHandler on_result);

private:
    using EventMatcher = std::function<bool(const std::string& event)>;
    using EventHandler = std::function<void(const std::string& event)>;

    void wait_event(EventMatcher matcher, std::chrono::milliseconds timeout, EventHandler on_event);
    void stop_wait();
    void finish(const nlohmann::json& result = nlohmann::json::object(), WebError error = WebError::none);
    void read_scan_results();
    void select(int id, bool added);
    void restore_others(int id, bool added, WebError error);

    WpaClient     wpa_;             // kênh nói chuyện với wpa_supplicant
    Timer         wait_timer_;      // timeout cho wait_event
    bool          busy_ = false;    // đang có scan/connect/forget
    ResultHandler on_result_;       // callback của thao tác đang chạy
    EventMatcher  wait_matcher_;    // sự kiện wait_event đang chờ
    EventHandler  wait_handler_;    // gọi khi gặp sự kiện đó hoặc hết giờ
    std::string   current_ssid_;    // SSID đang kết nối
};

} // namespace sensornode::web
