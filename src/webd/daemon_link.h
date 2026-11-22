#pragma once

#include "common/core/timer.h"
#include "common/ipc/unix_client.h"
#include "webd/error.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace sensornode::web {

// DaemonLink là kênh RPC (gọi lệnh và chờ trả lời) từ webd tới một daemon.
class DaemonLink {
public:
    struct Result {
        WebError       error = WebError::none;  // none, unavailable, timeout hoặc rejected
        nlohmann::json reply;                   // reply đầy đủ, null khi daemon không trả lời
        std::string    code;                    // mã lỗi của daemon, chỉ có khi error == rejected

        bool ok() const noexcept { return error == WebError::none; }
        const char* describe() const { return error == WebError::rejected ? code.c_str() : error_name(error); }
    };

    using ReplyHandler   = std::function<void(const Result&)>;
    using MessageHandler = std::function<void(const nlohmann::json& msg)>;
    using DownHandler    = std::function<void()>;

    DaemonLink(EventLoop& loop, std::string name, std::string path);

    DaemonLink(const DaemonLink&) = delete;
    DaemonLink& operator=(const DaemonLink&) = delete;

    void on_message(MessageHandler handler) { on_message_ = std::move(handler); }
    void on_down(DownHandler handler)       { on_down_ = std::move(handler); }
    void start() { client_.start(); }

    void call(nlohmann::json cmd, ReplyHandler on_reply, std::chrono::milliseconds timeout = std::chrono::seconds(5));

    bool up() const noexcept { return up_; }
    const std::string& name() const noexcept { return name_; }

private:
    struct Pending {
        ReplyHandler             on_reply;
        std::chrono::nanoseconds deadline;
    };

    void on_line(const std::string& line);
    void sweep();
    void fail_all(WebError error);

    std::string  name_;
    UnixClient   client_;
    Timer        sweep_timer_;
    bool         up_      = false;
    std::int64_t next_id_ = 1;
    std::map<std::int64_t, Pending> pending_; // Pending table
    MessageHandler on_message_;
    DownHandler    on_down_;
};

} // namespace sensornode::web
