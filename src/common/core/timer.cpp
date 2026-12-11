/* Linux có cơ chế timerfd: một bộ hẹn giờ của kernel được biểu diễn dưới dạng file descriptor.
 * + Khi hết giờ, fd có thể đọc (readable), nên epoll có thể theo dõi nó và trigger sự kiện.
 * + Đọc fd sẽ nhận về một số nguyên 8 byte, là số lần hết giờ kể từ lần đọc trước.
 */

#include "common/core/timer.h"
#include "common/core/event_loop.h"
 
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
 
#include <cerrno>
#include <stdexcept>
#include <system_error>
 
namespace sensornode {

namespace {
    [[noreturn]] void throw_errno(const char* what) {
        throw std::system_error(errno, std::generic_category(), what);
    }

    // Hàm chuyển đổi khoảng thời gian kiểu C++ (std::chrono) sang kiểu C mà kernel dùng
    timespec to_timespec(std::chrono::nanoseconds d) {
        if (d.count() < 0) {
            throw std::invalid_argument("Timer: negative duration");
        }
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(d);
        const auto nsec = d - secs;
    
        timespec ts{};
        ts.tv_sec  = static_cast<time_t>(secs.count());
        ts.tv_nsec = static_cast<long>(nsec.count());
        return ts;
    }
} // namespace

Timer::Timer(ExpireHandler on_expire)
    : on_expire_(std::move(on_expire)) {

    /* Khởi tạo timer với 3 flag:
     * + CLOCK_MONOTONIC: dùng đồng hồ monotonic. Nếu giờ hệ thống bị chỉnh, timer không bị ảnh hưởng.
     * + TFD_NONBLOCK: đọc khi chưa timeout sẽ trả về ngay với lỗi EAGAIN thay vì đứng chờ.
     * + TFD_CLOEXEC: fd tự đóng trong các tiến trình con được spawn
     */
    fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd_ < 0) throw_errno("timerfd_create");

    try {
        // Đăng ký fd với event loop: khi timer timeout thì gọi on_readable().
        EventLoop::instance().add(fd_, EPOLLIN, [this](std::uint32_t) { on_readable(); });
    } catch (...) {
        close(fd_);
        throw;
    }
}

Timer::~Timer() {
    EventLoop::instance().remove(fd_);
    close(fd_);
}

void Timer::start_periodic(std::chrono::nanoseconds period) {
    if (period.count() <= 0) {
        throw std::invalid_argument("Timer::start_periodic: period must be > 0");
    }

    arm(period, period);
}

void Timer::start_oneshot(std::chrono::nanoseconds delay) {
    if (delay.count() == 0) delay = std::chrono::nanoseconds{1};
    arm(delay, std::chrono::nanoseconds{0});
}

void Timer::stop() {
    arm(std::chrono::nanoseconds{0}, std::chrono::nanoseconds{0});
}

void Timer::arm(std::chrono::nanoseconds first, std::chrono::nanoseconds interval) {
    /* itimerspec là cấu trúc cấu hình của kernel:
     * + it_value: thời điểm timeout lần đầu
     * + it_interval: chu kỳ lặp.
     */
    itimerspec spec{};
    spec.it_value    = to_timespec(first);
    spec.it_interval = to_timespec(interval);

    // Apply cấu hình vào timer
    if (timerfd_settime(fd_, 0, &spec, nullptr) < 0) {
        throw_errno("timerfd_settime");
    }
}

void Timer::on_readable() {
    std::uint64_t expirations = 0;

    for (;;) {
        const ssize_t r = read(fd_, &expirations, sizeof expirations);
        if (r < 0) {
            if (errno == EINTR) continue;   // bị signal ngắt, thử lại
            if (errno == EAGAIN) return;    // không có gì để đọc.
            throw_errno("read(timerfd)");
        }

        if (r != static_cast<ssize_t>(sizeof expirations)) {
            throw std::runtime_error("read(timerfd): short read");
        }

        break;
    }

    on_expire_(expirations);
}

std::chrono::nanoseconds monotonic_now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    

    return std::chrono::seconds{ts.tv_sec} + std::chrono::nanoseconds{ts.tv_nsec};
}

} // namespace sensornode
