#include "common/wpa/wpa_client.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>

namespace sensornode {

namespace {

using namespace std::chrono_literals;

constexpr auto        kRetryDelay  = 5s;
constexpr auto        kPingPeriod  = 10s;
constexpr std::size_t kMaxDatagram = 8192;  // buffer nhận một gói

bool fill_addr(sockaddr_un& addr, const std::string& path) {
    addr = {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) return false;
    std::memcpy(addr.sun_path, path.c_str(), path.size());
    return true;
}

} // namespace

WpaClient::WpaClient(std::string local_dir, std::string ctrl_path)
    : ctrl_path_(std::move(ctrl_path)),
      local_dir_(std::move(local_dir)),
      retry_timer_([this](std::uint64_t) { try_open(); }),
      timeout_timer_([this](std::uint64_t) {
          SN_LOG_WARN("wpa", "no reply cmd=%s", queue_.empty() ? "?" : queue_.front().cmd.c_str());
          finish(false, "timeout");
      }),
      ping_timer_([this](std::uint64_t) {
          // wpa_supplicant khởi động lại thì monitor cũ mất, PING phát hiện để mở lại.
          request("PING", [this](bool replied, const std::string& reply) {
              if (!replied || reply.rfind("PONG", 0) != 0) lost("ping failed");
          });
      }) {}

WpaClient::~WpaClient() {
    // đóng hai socket và xoá file của chúng. 
    close_socket(cmd_fd_, cmd_local_);
    close_socket(ev_fd_, ev_local_);
}

void WpaClient::start() {
    try_open();
}

// Hàm tạo một datagram socket sẵn sàng nói chuyện với wpa_supplicant
int WpaClient::open_socket(std::string& local) {
    static std::atomic<unsigned> counter{0};
    local = local_dir_ + "/sn_wpa_" + std::to_string(getpid()) + "_" + std::to_string(counter++);

    /* self: địa chỉ của chính client, nơi nhận reply.
     * peer: địa chỉ control interface của wpa_supplicant.
     */
    sockaddr_un self{}, peer{};
    if (!fill_addr(self, local) || !fill_addr(peer, ctrl_path_)) return -1;

    // Tạo file socket
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    // Xoá file trùng tên (nếu còn sót lại)
    ::unlink(local.c_str());
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&self), sizeof(self)) != 0 ||
        ::connect(fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) != 0) {
        const int err = errno;
        ::close(fd);
        ::unlink(local.c_str());
        errno = err;
        return -1;
    }
    return fd;
}

// Đóng socket và xoá file của nó
void WpaClient::close_socket(int& fd, std::string& local) {
    if (fd >= 0) {
        EventLoop::instance().remove(fd); // gỡ khỏi epoll
        ::close(fd);
        fd = -1;
    }
    if (!local.empty()) ::unlink(local.c_str()); // xoá file socket của client
    local.clear();
}

// Thiết lập kết nối tới wpa_supplicant
void WpaClient::try_open() {

    /* Mở 2 socket. Ví dụ:
     * + /run/sensornode/sn_wpa_812_0 (lệnh)
     * + /run/sensornode/sn_wpa_812_1 (sự kiện).
     */
    cmd_fd_ = open_socket(cmd_local_);
    if (cmd_fd_ >= 0) ev_fd_ = open_socket(ev_local_);
    if (cmd_fd_ < 0 || ev_fd_ < 0) {
        if (!warned_) {
            SN_LOG_INFO("wpa", "cannot open control socket, will retry: %s path=%s",
                        log::errstr(errno).c_str(), ctrl_path_.c_str());
            warned_ = true;
        }
        close_socket(cmd_fd_, cmd_local_);
        close_socket(ev_fd_, ev_local_);
        retry_timer_.start_oneshot(kRetryDelay);
        return;
    }
    warned_ = false;
    EventLoop::instance().add(cmd_fd_, EPOLLIN, [this](std::uint32_t) { on_cmd_readable(); });
    EventLoop::instance().add(ev_fd_, EPOLLIN, [this](std::uint32_t) { on_event_readable(); });
    
    // gửi ATTACH để nhận sự kiện,
    if (::send(ev_fd_, "ATTACH", 6, 0) < 0) {
        lost("attach failed");
        return;
    }
    ping_timer_.start_periodic(kPingPeriod); // PING mỗi 10 s
    SN_LOG_INFO("wpa", "connected path=%s", ctrl_path_.c_str());
    send_next();    // gửi các lệnh đang chờ, nếu có
}

// Xử lý mất liên lạc với wpa_supplicant
void WpaClient::lost(const char* why) {
    if (cmd_fd_ < 0 && ev_fd_ < 0) return;  // đã xử lý, tránh làm 2 lần
    SN_LOG_WARN("wpa", "control socket lost: %s", why);
    ping_timer_.stop();
    timeout_timer_.stop();
    close_socket(cmd_fd_, cmd_local_);
    close_socket(ev_fd_, ev_local_);
    busy_ = false;
    auto pending = std::move(queue_);
    queue_.clear();
    for (auto& waiting : pending) waiting.on_reply(false, "unavailable");
    retry_timer_.start_oneshot(kRetryDelay);
}

// Hàm này gửi lệnh cmd tới wpa_supplicant và khi có kết quả thì gọi reply handler
void WpaClient::request(std::string cmd, ReplyHandler on_reply, std::chrono::milliseconds timeout) {
    if (!connected()) {
        on_reply(false, "unavailable");
        return;
    }
    queue_.push_back({std::move(cmd), std::move(on_reply), timeout});
    send_next();
}

// Gửi các request trong hàng đợi tới socket lệnh
void WpaClient::send_next() {
    if (busy_ || queue_.empty() || !connected()) return; // đang chờ reply, hàng rỗng hoặc chưa kết nối
    const Pending& next = queue_.front();
    if (::send(cmd_fd_, next.cmd.data(), next.cmd.size(), 0) < 0) {
        lost(std::strerror(errno));
        return;
    }
    busy_ = true;

    /* Bật hẹn giờ, nếu đến timeout mà không nhận được reply
     * thì chủ động kết thúc lệnh.
     */
    timeout_timer_.start_oneshot(next.timeout);
}

// Kết thúc lệnh đang chờ
void WpaClient::finish(bool replied, const std::string& reply) {
    timeout_timer_.stop();
    busy_ = false;
    if (queue_.empty()) return;
    ReplyHandler on_reply = std::move(queue_.front().on_reply);
    queue_.pop_front();
    on_reply(replied, reply);
    send_next();
}

// Nhận reply trên socket lệnh
void WpaClient::on_cmd_readable() {
    char buf[kMaxDatagram];
    const ssize_t n = ::recv(cmd_fd_, buf, sizeof(buf), 0);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) lost(std::strerror(errno));
        return;
    }
    if (!busy_) return;
    finish(true, std::string(buf, static_cast<std::size_t>(n)));
}

// Nhận sự kiện mà wpa_supplicant đẩy về
void WpaClient::on_event_readable() {
    char buf[kMaxDatagram];
    const ssize_t n = ::recv(ev_fd_, buf, sizeof(buf), 0);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) lost(std::strerror(errno));
        return;
    }
    std::string msg(buf, static_cast<std::size_t>(n));
    // Event có dạng "<3>CTRL-EVENT-...", phản hồi của ATTACH là "OK\n".
    if (msg.empty() || msg.front() != '<') return;
    const auto close = msg.find('>');
    if (close == std::string::npos) return;
    msg.erase(0, close + 1);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
    if (on_event_) on_event_(msg);
}

} // namespace sensornode
