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

    Wifi();

    void start() { wpa_.start(); } // kết nối tới wpa_supplicant
    bool available() const noexcept { return wpa_.up(); }

    void status(StatusHandler on_status);

    void scan(ResultHandler on_result);
    void connect(const std::string& ssid, const std::string& psk, bool hidden, ResultHandler on_result);
    void forget(ResultHandler on_result);

private:
    using EventMatcher = std::function<bool(const std::string& event)>;
    using EventHandler = std::function<void(const std::string& event)>;

    // Thông tin của lần connect() đang chạy, dùng chung cho các bước.
    struct ConnectJob {
        std::string ssid;               // tên mạng, dạng chuỗi byte thật (chưa escape)
        std::string psk;                // rỗng là mạng mở
        bool        hidden       = false;
        int         id           = -1;      // network id trong wpa_supplicant
        bool        added        = false;   // id do ADD_NETWORK tạo, phải xoá nếu kết nối thất bại
        std::size_t pending_sets = 0;       // số lệnh SET_NETWORK chưa có reply
        bool        set_failed   = false;
    };

    void wait_event(EventMatcher matcher, std::chrono::milliseconds timeout, EventHandler on_event);
    void stop_wait();
    void finish(const nlohmann::json& result = nlohmann::json::object(), WebError error = WebError::none);
    void read_scan_results();

    // Các bước của connect()
    void find_network();
    void add_network();
    void configure();
    void select();
    void wait_connected();
    void save_connected();
    void restore_others(WebError error);

    WpaClient     wpa_;             // kênh nói chuyện với wpa_supplicant
    Timer         wait_timer_;      // timeout cho wait_event
    bool          busy_ = false;    // đang có scan/connect/forget
    ResultHandler on_result_;       // callback của thao tác đang chạy
    EventMatcher  wait_matcher_;    // sự kiện wait_event đang chờ
    EventHandler  wait_handler_;    // gọi khi gặp sự kiện đó hoặc hết giờ
    std::string   current_ssid_;    // SSID đang kết nối
    ConnectJob    connect_;         // lần connect() đang chạy
};

} // namespace sensornode::web
