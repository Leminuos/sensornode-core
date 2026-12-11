#include "common/ipc/unix_client.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>

namespace sensornode {

namespace {

using namespace std::chrono_literals;

constexpr auto        kRetryDelay = 2s;
constexpr std::size_t kMaxLine    = 64 * 1024;
constexpr std::size_t kMaxOut     = 64 * 1024;

} // namespace

UnixClient::UnixClient(std::string path)
    : path_(std::move(path)),
      retry_timer_([this](std::uint64_t) { try_connect(); }) {}

UnixClient::~UnixClient() {
    drop();
}

void UnixClient::start() {
    try_connect();
}

void UnixClient::stop() {
    retry_timer_.stop(); // huỷ lịch reconnect, nếu đang chờ
    drop();              // đóng socket
    in_.clear();         // giải phóng buffer in
}

/* Gửi một line tới server. Hàm trả false nếu không gửi được
 * (chưa kết nối, buffer đầy hoặc kết nối vừa đứt)
 */
bool UnixClient::send(std::string_view line) {
    if (fd_ < 0 || out_.size() + line.size() + 1 > kMaxOut) return false;
    out_.append(line);
    out_.push_back('\n');
    if (!flush_out()) { // socket lỗi (ví dụ: server die)
        lost();
        return false;
    }

    // Nếu còn dữ liệu chưa gửi hết thì bật EPOLLOUT.
    update_events();
    return true;
}

/* Hàm này thử kết nối tới server.
 * - Thành công thì đăng ký socket vào loop và trigger callback on_connect_
 * - Thất bại thì hẹn 2 giây sau retry
 */
void UnixClient::try_connect() {
    // Tạo địa chỉ
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path_.size() >= sizeof(addr.sun_path)) {
        SN_LOG_ERR("ipc", "socket path too long path=%s", path_.c_str());
        return;
    }
    std::memcpy(addr.sun_path, path_.c_str(), path_.size());

    // Tạo socket và kết nối
    fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0 || ::connect(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (!warned_) { // Chỉ log một lần
            SN_LOG_INFO("ipc", "cannot connect, will retry: %s path=%s", log::errstr(errno).c_str(), path_.c_str());
            warned_ = true;
        }

        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;

        // hẹn timer retry sau 2 giây.
        retry_timer_.start_oneshot(kRetryDelay);
        return;
    }

    warned_ = false;    // lần mất kết nối sau sẽ được log lại
    in_.clear();
    out_.clear();       // xoá dữ liệu cũ của kết nối trước
    events_ = EPOLLIN;
    EventLoop::instance().add(fd_, events_, [this](std::uint32_t revents) { on_ready(revents); });
    SN_LOG_INFO("ipc", "connected path=%s", path_.c_str());
    if (on_connect_) on_connect_();
}

void UnixClient::on_ready(std::uint32_t revents) {
    if (revents & EPOLLOUT) {
        // gửi nốt phần còn lại trong buffer out
        if (!flush_out()) {
            lost();
            return;
        }
        update_events();
    }
    if (revents & (EPOLLIN | EPOLLHUP | EPOLLERR)) on_readable();
}

// Hàm này cố gẳng đẩy toàn bộ dữ liệu trong buffer out xuống socket
bool UnixClient::flush_out() {
    while (!out_.empty()) {
        const ssize_t n = ::send(fd_, out_.data(), out_.size(), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno == EAGAIN || errno == EWOULDBLOCK; // buffer kernel đầy
        }
        out_.erase(0, static_cast<std::size_t>(n));
    }
    return true;
}

void UnixClient::update_events() {
    if (fd_ < 0) return;
    
    // bật EPOLLOUT khi có dữ liệu chờ gửi trong buffer
    const std::uint32_t want = out_.empty() ? EPOLLIN : (EPOLLIN | EPOLLOUT);
    if (want == events_) return; // không đổi thì không gọi syscall
    EventLoop::instance().modify(fd_, want);
    events_ = want;
}

// Hàm này xử lý mất kết nối ngoài ý muốn
void UnixClient::lost() {
    SN_LOG_INFO("ipc", "disconnected path=%s", path_.c_str());
    drop();
    retry_timer_.start_oneshot(kRetryDelay);
    if (on_disconnect_) on_disconnect_();
}

// Đọc dữ liệu từ server, cắt thành từng line và giao cho on_line_
void UnixClient::on_readable() {
    if (fd_ < 0) return;
    char buf[4096];
    const ssize_t n = ::read(fd_, buf, sizeof(buf));
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) {
        lost();
        return;
    }

    in_.append(buf, static_cast<std::size_t>(n));

    std::size_t nl;
    while (fd_ >= 0 && (nl = in_.find('\n')) != std::string::npos) {
        const std::string line = in_.substr(0, nl);
        in_.erase(0, nl + 1);
        if (on_line_) on_line_(line);
    }

    if (in_.size() > kMaxLine) {
        SN_LOG_WARN("ipc", "line too long, dropped path=%s", path_.c_str());
        in_.clear();
    }
}

void UnixClient::drop() {
    if (fd_ < 0) return;
    EventLoop::instance().remove(fd_);
    ::close(fd_);
    fd_ = -1;
    out_.clear();
}

} // namespace sensornode
