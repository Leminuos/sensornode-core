#include "common/wpa_client.h"

#include "common/event_loop.h"
#include "common/log.h"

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
constexpr std::size_t kMaxDatagram = 8192;

bool fill_addr(sockaddr_un& addr, const std::string& path) {
    addr = {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) return false;
    std::memcpy(addr.sun_path, path.c_str(), path.size());
    return true;
}

} // namespace

WpaClient::WpaClient(EventLoop& loop, std::string ctrl_path, std::string local_dir)
    : loop_(loop),
      ctrl_path_(std::move(ctrl_path)),
      local_dir_(std::move(local_dir)),
      retry_timer_(loop, [this](std::uint64_t) { try_open(); }),
      timeout_timer_(loop, [this](std::uint64_t) {
          SN_LOG_WARN("wpa", "no reply cmd=%s", queue_.empty() ? "?" : queue_.front().cmd.c_str());
          finish(false, "timeout");
      }),
      ping_timer_(loop, [this](std::uint64_t) {
          // wpa_supplicant khởi động lại thì monitor cũ mất, PING phát hiện để mở lại.
          request("PING", [this](bool ok, const std::string& text) {
              if (!ok || text.rfind("PONG", 0) != 0) lost("ping failed");
          });
      }) {}

WpaClient::~WpaClient() {
    close_socket(cmd_fd_, cmd_local_);
    close_socket(ev_fd_, ev_local_);
}

void WpaClient::start() {
    try_open();
}

int WpaClient::open_socket(std::string& local) {
    static std::atomic<unsigned> counter{0};
    local = local_dir_ + "/sn_wpa_" + std::to_string(getpid()) + "_" + std::to_string(counter++);

    sockaddr_un self{}, peer{};
    if (!fill_addr(self, local) || !fill_addr(peer, ctrl_path_)) return -1;

    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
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

void WpaClient::close_socket(int& fd, std::string& local) {
    if (fd >= 0) {
        loop_.remove(fd);
        ::close(fd);
        fd = -1;
    }
    if (!local.empty()) ::unlink(local.c_str());
    local.clear();
}

void WpaClient::try_open() {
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
    loop_.add(cmd_fd_, EPOLLIN, [this](std::uint32_t) { on_cmd_readable(); });
    loop_.add(ev_fd_, EPOLLIN, [this](std::uint32_t) { on_event_readable(); });
    if (::send(ev_fd_, "ATTACH", 6, 0) < 0) {
        lost("attach failed");
        return;
    }
    ping_timer_.start_periodic(kPingPeriod);
    SN_LOG_INFO("wpa", "connected path=%s", ctrl_path_.c_str());
    send_next();
}

void WpaClient::lost(const char* why) {
    if (cmd_fd_ < 0 && ev_fd_ < 0) return;
    SN_LOG_WARN("wpa", "control socket lost: %s", why);
    ping_timer_.stop();
    timeout_timer_.stop();
    close_socket(cmd_fd_, cmd_local_);
    close_socket(ev_fd_, ev_local_);
    busy_ = false;
    auto pending = std::move(queue_);
    queue_.clear();
    for (auto& p : pending) p.cb(false, "unavailable");
    retry_timer_.start_oneshot(kRetryDelay);
}

void WpaClient::request(std::string cmd, ReplyHandler cb, std::chrono::milliseconds timeout) {
    if (!up()) {
        cb(false, "unavailable");
        return;
    }
    queue_.push_back({std::move(cmd), std::move(cb), timeout});
    send_next();
}

void WpaClient::send_next() {
    if (busy_ || queue_.empty() || !up()) return;
    const Pending& p = queue_.front();
    if (::send(cmd_fd_, p.cmd.data(), p.cmd.size(), 0) < 0) {
        lost(std::strerror(errno));
        return;
    }
    busy_ = true;
    timeout_timer_.start_oneshot(p.timeout);
}

void WpaClient::finish(bool ok, const std::string& text) {
    timeout_timer_.stop();
    busy_ = false;
    if (queue_.empty()) return;
    ReplyHandler cb = std::move(queue_.front().cb);
    queue_.pop_front();
    cb(ok, text);
    send_next();
}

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
