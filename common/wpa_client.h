#pragma once

#include "common/timer.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace sensornode {

class EventLoop;

// Client cho control interface của wpa_supplicant (Unix datagram socket, xem wpa_cli).
// Một socket gửi lệnh tuần tự, một socket ATTACH để nhận event "CTRL-EVENT-...".
class WpaClient {
public:
    // ok là false khi không gửi được hoặc quá thời gian, text là phản hồi nguyên văn.
    using ReplyHandler = std::function<void(bool ok, const std::string& text)>;
    using EventHandler = std::function<void(const std::string& event)>;

    // ctrl_path: socket của interface, vd /run/wpa_supplicant/wlan0.
    // local_dir: nơi tạo socket phía client, process phải ghi được.
    WpaClient(EventLoop& loop, std::string ctrl_path, std::string local_dir = "/tmp");
    ~WpaClient();

    WpaClient(const WpaClient&) = delete;
    WpaClient& operator=(const WpaClient&) = delete;

    void on_event(EventHandler h) { on_event_ = std::move(h); }
    void start();

    bool up() const noexcept { return cmd_fd_ >= 0 && ev_fd_ >= 0; }

    void request(std::string cmd, ReplyHandler cb, std::chrono::milliseconds timeout = std::chrono::seconds(3));

private:
    struct Pending {
        std::string              cmd;
        ReplyHandler             cb;
        std::chrono::milliseconds timeout;
    };

    int  open_socket(std::string& local);
    void close_socket(int& fd, std::string& local);
    void try_open();
    void lost(const char* why);
    void send_next();
    void finish(bool ok, const std::string& text);
    void on_cmd_readable();
    void on_event_readable();

    EventLoop&  loop_;
    std::string ctrl_path_;
    std::string local_dir_;
    int         cmd_fd_ = -1;
    int         ev_fd_  = -1;
    std::string cmd_local_;
    std::string ev_local_;
    bool        busy_   = false;
    bool        warned_ = false;
    std::deque<Pending> queue_;
    Timer       retry_timer_;
    Timer       timeout_timer_;
    Timer       ping_timer_;
    EventHandler on_event_;
};

} // namespace sensornode
