#pragma once

#include "common/core/timer.h"
#include "common/ipc/unix_client.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace sensornode::web {

class DaemonClient {
public:
    enum class Status {
        ok,
        unavailable,  // chưa kết nối hoặc mất kết nối
        timeout,      // không có response trong thời gian chờ
        rejected,     // daemon trả về lỗi
    };

    struct Reply {
        Status         status = Status::ok;
        nlohmann::json result;  // chỉ có khi ok
        std::string    error;   // mã lỗi của daemon, chỉ có khi rejected

        bool ok() const noexcept { return status == Status::ok; }
        const char* describe() const;
    };

    using ReplyHandler = std::function<void(const Reply&)>;
    using EventHandler = std::function<void(const std::string& event, const nlohmann::json& data)>;
    using StateHandler = std::function<void()>;

    DaemonClient(std::string name, const char* socket);

    DaemonClient(const DaemonClient&) = delete;
    DaemonClient& operator=(const DaemonClient&) = delete;

    void on_ready(StateHandler handler)  { on_ready_ = std::move(handler); }
    void on_event(EventHandler handler)  { on_event_ = std::move(handler); }
    void on_lost(StateHandler handler)   { on_lost_ = std::move(handler); }
    void start() { client_.start(); }

    void send_request(const std::string& method, nlohmann::json params, ReplyHandler on_reply,
                      std::chrono::milliseconds timeout = std::chrono::seconds(5));

    void get_state(ReplyHandler on_reply, const std::vector<std::string>& sections = {});

    bool ready() const noexcept { return ready_; }

private:
    struct Pending {
        ReplyHandler             on_reply;
        std::chrono::nanoseconds deadline;
    };

    void on_line(const std::string& line);
    void on_response(const nlohmann::json& msg);
    void on_daemon_event(const nlohmann::json& msg);
    void on_disconnect();
    void check_timeouts();

    void finish(std::int64_t id, const Reply& reply);

    std::string  name_;
    UnixClient   client_;
    Timer        timeout_timer_;
    bool         ready_   = false;
    std::int64_t next_id_ = 1;
    std::map<std::int64_t, Pending> pending_;
    StateHandler on_ready_;
    EventHandler on_event_;
    StateHandler on_lost_;
};

} // namespace sensornode::web
