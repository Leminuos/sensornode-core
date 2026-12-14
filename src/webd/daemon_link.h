#pragma once

#include "common/core/timer.h"
#include "common/ipc/socket_paths.h"
#include "common/ipc/unix_client.h"
#include "webd/error.h"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace sensornode::web {

/**
 * Kênh RPC từ webd tới một daemon qua Unix socket, xem docs/PROTOCOL.md.
 * call() gửi request và gọi handler đúng một lần: khi có response, hết thời gian chờ hoặc mất kết nối.
 */
class DaemonLink {
public:
    struct Result {
        WebError       error = WebError::none;  // none, unavailable, timeout hoặc rejected
        nlohmann::json result;                  // result của response, null khi không thành công
        std::string    code;                    // mã lỗi daemon trả về, chỉ có khi error == rejected

        bool ok() const noexcept { return error == WebError::none; }
        const char* describe() const { return error == WebError::rejected ? code.c_str() : error_name(error); }
    };

    using ReplyHandler = std::function<void(const Result&)>;
    using EventHandler = std::function<void(const std::string& event, const nlohmann::json& data)>;   // gồm cả hello
    using DownHandler  = std::function<void()>;

    DaemonLink(std::string name, const char* socket);

    DaemonLink(const DaemonLink&) = delete;
    DaemonLink& operator=(const DaemonLink&) = delete;

    void on_event(EventHandler handler) { on_event_ = std::move(handler); }
    void on_down(DownHandler handler)   { on_down_ = std::move(handler); }
    void start() { client_.start(); }

    void call(const std::string& method, nlohmann::json params, ReplyHandler on_reply,
              std::chrono::milliseconds timeout = std::chrono::seconds(5));

    // true sau khi daemon gửi hello, false khi mất kết nối.
    bool up() const noexcept { return up_; }
    const std::string& name() const noexcept { return name_; }

private:
    struct Pending {
        ReplyHandler             on_reply;
        std::chrono::nanoseconds deadline;
    };

    void on_line(const std::string& line);
    void handle_response(const nlohmann::json& msg);
    void handle_event(const nlohmann::json& msg);
    void on_disconnect();
    void expire_pending();
    void fail_all(WebError error);

    std::string  name_;
    UnixClient   client_;
    Timer        expire_timer_;     // kiểm tra request quá hạn, chỉ chạy khi còn request chờ
    bool         up_      = false;
    std::int64_t next_id_ = 1;
    std::map<std::int64_t, Pending> pending_;   // request đang chờ response, theo request_id
    EventHandler on_event_;
    DownHandler  on_down_;
};

// Các daemon mà webd nói chuyện cùng.
class Daemons {
public:
    DaemonLink telemetry{"telemetryd", kTelemetrySocket};
    DaemonLink settings{"settingsd", kSettingsSocket};
    DaemonLink ota{"otad", kOtaSocket};
    DaemonLink power{"powerd", kPowerSocket};

    std::array<DaemonLink*, 4> all() { return {&telemetry, &settings, &ota, &power}; }

    void start() {
        for (DaemonLink* link : all()) link->start();
    }
};

} // namespace sensornode::web
