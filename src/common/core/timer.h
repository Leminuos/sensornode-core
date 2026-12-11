#pragma once

#include <chrono>
#include <cstdint>
#include <functional>

namespace sensornode {

class Timer {
public:
    using ExpireHandler = std::function<void(std::uint64_t expirations)>;

    explicit Timer(ExpireHandler on_expire);
    ~Timer();

    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;
    Timer(Timer&&) = delete;
    Timer& operator=(Timer&&) = delete;

    void start_periodic(std::chrono::nanoseconds period);
    void start_oneshot(std::chrono::nanoseconds delay);

    void stop();

private:
    void arm(std::chrono::nanoseconds first, std::chrono::nanoseconds interval);
    void on_readable();
    ExpireHandler on_expire_;
    int fd_ = -1;
};

std::chrono::nanoseconds monotonic_now();

} // namespace sensornode
