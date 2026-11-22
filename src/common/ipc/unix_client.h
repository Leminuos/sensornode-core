#pragma once

#include "common/core/timer.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace sensornode {

class EventLoop;

class UnixClient {
public:
    using LineHandler  = std::function<void(const std::string& line)>;
    using StateHandler = std::function<void()>;

    UnixClient(EventLoop& loop, std::string path);
    ~UnixClient();

    UnixClient(const UnixClient&) = delete;
    UnixClient& operator=(const UnixClient&) = delete;

    void on_line(LineHandler handler)          { on_line_ = std::move(handler); }
    void on_connect(StateHandler handler)      { on_connect_ = std::move(handler); }
    void on_disconnect(StateHandler handler)   { on_disconnect_ = std::move(handler); }
    void start();
    void stop();

    bool send(std::string_view line);
    bool connected() const noexcept { return fd_ >= 0; }

private:
    void try_connect();
    void on_ready(std::uint32_t revents);
    void on_readable();
    bool flush_out();
    void update_events();
    void lost();
    void drop();

    EventLoop&  loop_;          // Tham chiếu tới event loop của daemon
    std::string path_;          // Đường dẫn socket của server
    int         fd_ = -1;       // Socket đang kết nối
    std::string in_;            // Buffer nhận
    std::string out_;           // buffer gửi
    std::uint32_t events_ = 0;  // Các sự kiện đăng ký với epoll
    bool        warned_ = false;
    Timer       retry_timer_;
    LineHandler  on_line_;
    StateHandler on_connect_;
    StateHandler on_disconnect_;
};

} // namespace sensornode
