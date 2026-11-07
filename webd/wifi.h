#pragma once

#include "common/timer.h"
#include "common/wpa_client.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <string>

namespace sensornode::web {

// Quét, kết nối, quên mạng Wi-Fi qua wpa_supplicant. Mỗi lúc chỉ một thao tác.
class Wifi {
public:
    // error rỗng là thành công: "unavailable", "busy", "timeout", "auth_failed", "invalid_value".
    using Done   = std::function<void(const std::string& error, const nlohmann::json& result)>;
    using Status = std::function<void(const nlohmann::json& status)>;

    Wifi(EventLoop& loop, std::string ctrl_path, std::string local_dir);

    void start() { wpa_.start(); }
    bool available() const noexcept { return wpa_.up(); }

    // {"ssid", "signal_dbm", "security", "connected"} hoặc null khi không hỏi được wpa_supplicant.
    void status(Status cb);

    void scan(Done cb);                                                // result: {"networks": [...]}
    // hidden: SSID do người dùng tự nhập, dò cả access point ẩn SSID.
    void connect(const std::string& ssid, const std::string& psk, bool hidden, Done cb);
    void forget(Done cb);

private:
    void wait_event(std::function<bool(const std::string&)> match, std::chrono::milliseconds timeout,
                    std::function<void(const std::string& event)> cb);
    void stop_wait();
    void finish(const std::string& error, const nlohmann::json& result = nlohmann::json::object());
    void read_scan_results();
    void select(int id, bool added);
    void restore_others(int id, bool added, const std::string& error);

    WpaClient   wpa_;
    Timer       wait_timer_;
    bool        busy_ = false;
    Done        done_;
    std::function<bool(const std::string&)>        wait_match_;
    std::function<void(const std::string& event)>  wait_cb_;
    std::string current_ssid_;
};

} // namespace sensornode::web
