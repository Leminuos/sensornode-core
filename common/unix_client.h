#pragma once

#include "common/timer.h"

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

    void on_line(LineHandler h)          { on_line_ = std::move(h); }
    void on_connect(StateHandler h)      { on_connect_ = std::move(h); }
    void on_disconnect(StateHandler h)   { on_disconnect_ = std::move(h); }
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

    EventLoop&  loop_;
    std::string path_;
    int         fd_ = -1;
    std::string in_;
    std::string out_;
    std::uint32_t events_ = 0;
    bool        warned_ = false;
    Timer       retry_timer_;
    LineHandler  on_line_;
    StateHandler on_connect_;
    StateHandler on_disconnect_;
};

} // namespace sensornode
