#include "common/ipc/unix_server.h"
#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace sensornode {

namespace {

constexpr int kBacklog = 16;

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// Tạo địa chỉ socket từ path, throw nếu path rỗng hoặc dài quá 108 byte.
sockaddr_un make_addr(const std::string& path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof addr.sun_path) {
        throw std::invalid_argument("UnixServer: invalid socket path '" + path + "'");
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return addr;
}

// Inode của file tại path, 0 nếu file không tồn tại.
ino_t inode_of(const std::string& path) {
    struct stat st{};
    return lstat(path.c_str(), &st) == 0 ? st.st_ino : 0;
}

// Kiểm tra file socket cũ có còn process nào đang listen hay không
bool socket_in_use(const std::string& path) {
    const int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (probe < 0) throw_errno("socket");

    const sockaddr_un addr = make_addr(path);
    const int r = connect(probe, reinterpret_cast<const sockaddr*>(&addr), sizeof addr);
    const int err = errno;
    ::close(probe);

    if (r == 0 || err == EAGAIN) return true; // có process đang listen
    if (err == ECONNREFUSED) return false;    // file socket tồn tại nhưng không ai listen
    throw std::system_error(err, std::generic_category(), "connect(" + path + ")");
}

// Dọn socket file cũ còn sót từ lần chạy trước
void remove_stale_socket(const std::string& path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) < 0) {
        if (errno == ENOENT) return;        // Nếu file không tồn tại
        throw_errno("lstat(" + path + ")");
    }
    if (!S_ISSOCK(st.st_mode)) { // Nếu file không phải socket
        throw std::runtime_error(path + " exists and is not a socket");
    }
    if (socket_in_use(path)) {  // Nếu file đang được process khác listen
        throw std::runtime_error(path + ": another instance is already listening");
    }

    // Xoá file socket
    if (unlink(path.c_str()) < 0) throw_errno("unlink(" + path + ")");
}

// bind() sao cho socket file sinh ra có đúng quyền mode.
void bind_with_mode(int fd, const sockaddr_un& addr, mode_t mode) {
    const mode_t old_mask = umask(~mode & 0777);
    const int r = bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr);
    const int err = errno;
    umask(old_mask);
    if (r < 0) {
        throw std::system_error(err, std::generic_category(),
                                std::string("bind(") + addr.sun_path + ")");
    }
}

// Báo lỗi cho client trước khi đóng để phía client biết lý do thay vì chỉ thấy kết nối bị disconnected.
void reject_client(int fd, const PeerCred& cred, const char* reason) {
    const std::string msg = "{\"type\":\"response\",\"request_id\":null,\"error\":\"busy\"}\n";
    (void)::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    ::close(fd);
    SN_LOG_WARN("ipc", "client rejected: %s pid=%d uid=%d gid=%d", reason,
                static_cast<int>(cred.pid), static_cast<int>(cred.uid), static_cast<int>(cred.gid));
}

} // namespace

UnixServer::UnixServer(std::string path, mode_t mode, std::size_t max_clients, std::size_t max_line, std::size_t max_pending_out)
    : path_(std::move(path))
    , mode_(mode)
    , max_clients_(max_clients)
    , max_line_(max_line)
    , max_pending_out_(max_pending_out) {
    open_listener();
}

UnixServer::~UnixServer() {
    // Gỡ các fd còn tồn đọng khỏi EventLoop
    for (const auto& kv : clients_) {
        EventLoop::instance().remove(kv.second->fd);
        ::close(kv.second->fd);
    }
    clients_.clear();

    EventLoop::instance().remove(listen_fd_);
    ::close(listen_fd_);

    /* Chỉ unlink file socket nếu inode trùng với lúc tạo. Nếu trong lúc chạy có ai xoá file
     * rồi một instance khác tạo socket mới ở cùng path thì ta không xoá nhầm socket của họ.
     */
    if (inode_of(path_) == sock_ino_) unlink(path_.c_str());
}

// Tạo socket listen và đăng ký với event loop.
void UnixServer::open_listener() {
    const sockaddr_un addr = make_addr(path_);
    remove_stale_socket(path_);

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) throw_errno("socket");

    try {
        bind_with_mode(listen_fd_, addr, mode_);
        sock_ino_ = inode_of(path_);

        if (listen(listen_fd_, kBacklog) < 0) throw_errno("listen");

        /* Đăng ký với EventLoop, event được trigger khi listen fd có EPOLLIN,
         * tức là có kết nối đang chờ
         */
        EventLoop::instance().add(listen_fd_, EPOLLIN, [this](std::uint32_t) { accept_clients(); });
    } catch (...) {
        ::close(listen_fd_);
        if (sock_ino_ != 0) unlink(path_.c_str());
        throw;
    }
}

void UnixServer::accept_clients() {
    // Lấy hết các kết nối đang chờ trong backlog cho tới khi gặp EAGAIN.
    for (;;) {
        // lấy một kết nối ra khỏi backlog và trả fd mới cho client đó
        const int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0) {
            add_client(fd);
            continue;
        }

        /* EINTR: bị tín hiệu ngắt, thử lại.
         * ECONNABORTED: client đã huỷ kết nối trước khi kịp accept. Bỏ qua kết nối đó.
         */
        if (errno == EINTR || errno == ECONNABORTED) continue;
        if (errno != EAGAIN) SN_LOG_ERR("ipc", "accept failed: %s", log::errstr(errno).c_str());
        return;
    }
}

// Lấy peer cred, kiểm tra giới hạn, đăng ký client với event loop và báo on_connect.
void UnixServer::add_client(int fd) {
    ucred cr{};
    socklen_t len = sizeof cr;

    // Đọc thông tin cred của process ở đầu kia
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0) {
        SN_LOG_ERR("ipc", "peer credentials failed: %s", log::errstr(errno).c_str());
        ::close(fd);
        return;
    }
    const PeerCred cred{cr.pid, cr.uid, cr.gid};

    if (clients_.size() >= max_clients_) {
        reject_client(fd, cred, "too many clients");
        return;
    }

    const ClientId id = next_id_++;
    try {
        EventLoop::instance().add(fd, EPOLLIN, [this, id](std::uint32_t ev) { on_client_ready(id, ev); });
    } catch (...) {
        ::close(fd);
        throw;
    }
    clients_.emplace(id, std::make_unique<Client>(Client{fd, cred, {}, {}, EPOLLIN, false}));

    if (on_connect_ && !on_connect_(id, cred)) {
        close(id, "rejected by policy");
    }
}

// Callback mà EventLoop gọi khi fd của client có sự kiện.
void UnixServer::on_client_ready(ClientId id, std::uint32_t revents) {
    if (revents & EPOLLERR) {
        close(id, "socket error");
        return;
    }
    if (revents & (EPOLLIN | EPOLLHUP)) {
        if (!read_from(id)) return;
    }
    if (revents & (EPOLLOUT | EPOLLHUP)) {
        write_pending(id);
    }
}

// Đọc tới khi socket hết dữ liệu, chuyển từng dòng hoàn chỉnh cho on_line.
bool UnixServer::read_from(ClientId id) {
    char buf[4096];
    for (;;) {
        Client* c = find(id);
        if (!c) return false;

        const ssize_t n = recv(c->fd, buf, sizeof buf, 0);
        if (n > 0) {
            c->in.append(buf, static_cast<std::size_t>(n));
            if (!dispatch_lines(id)) return false;
            continue;
        }
        if (n == 0) {   // client đóng chiều gửi (EOF)
            c->peer_closed = true;
            break;
        }
        if (errno == EINTR) continue;       // Tín hiệu ngắt
        if (errno == EAGAIN) break;         // Hết dữ liệu
        close(id, std::strerror(errno));
        return false;
    }

    return finish_io(id);
}

// Tách các dòng hoàn chỉnh khỏi buffer nhận và gọi on_line
bool UnixServer::dispatch_lines(ClientId id) {

    /* Vòng for gọi lại find(id) sau mỗi dòng, vì on_line_ có thể đã đóng client.
     * Vòng chỉ thoát với điều kiện c == nullptr khi client đã mất nên dòng cuối
     * return false có nghĩa là client đã bị đóng.
     */
    for (Client* c = find(id); c != nullptr; c = find(id)) {
        const std::size_t nl = c->in.find('\n');

        // Nếu không có \n -> phần dữ liệu này là một dòng dở dang
        if (nl == std::string::npos) {
            if (c->in.size() <= max_line_) return true;

            /* Nếu dữ liệu dài hơn max_line thì đóng client. Nếu không kiểm tra, một client
             * gửi mãi mà không có \n sẽ làm buffer phình vô hạn và ăn hết RAM.
             */
            close(id, "line too long");
            return false;
        }

        std::string line = c->in.substr(0, nl); // lấy dòng, không gồm \n
        c->in.erase(0, nl + 1);                 // xóa dòng đó và \n khỏi buffer
        if (!line.empty() && line.back() == '\r') line.pop_back();  // Bỏ \r ở cuối (nếu có)

        if (line.size() > max_line_) {
            close(id, "line too long");
            return false;
        }
        if (!line.empty() && on_line_) on_line_(id, line);
    }

    return false;
}

// Ghi buffer pending gửi xuống socket tới khi hết hoặc socket đầy.
bool UnixServer::write_pending(ClientId id) {
    Client* c = find(id);
    if (!c) return false;

    while (!c->out.empty()) {
        const ssize_t n = ::send(c->fd, c->out.data(), c->out.size(), MSG_NOSIGNAL);
        if (n > 0) {
            // Xóa phần đã gửi khỏi buffer out
            c->out.erase(0, static_cast<std::size_t>(n));
            continue;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN) break;     // buffer kernel đầy
        close(id, std::strerror(errno));
        return false;
    }
    
    return finish_io(id);
}

bool UnixServer::finish_io(ClientId id) {
    Client* c = find(id);
    if (!c) return false;

    // server gửi nốt dữ liệu trước khi đóng client
    if (c->peer_closed && c->out.empty()) {
        close(id, "peer closed");
        return false;
    }

    std::uint32_t want = 0;
    if (!c->peer_closed)  want |= EPOLLIN;
    if (!c->out.empty())  want |= EPOLLOUT;

    if (want != c->events) {
        EventLoop::instance().modify(c->fd, want);
        c->events = want;
    }
    return true;
}

bool UnixServer::send(ClientId id, std::string_view line) {
    Client* c = find(id);
    if (!c) return false;

    // Nếu dữ liệu chờ gửi vượt 64 KiB thì đóng client 
    if (c->out.size() + line.size() + 1 > max_pending_out_) {
        close(id, "output buffer full (slow client)");
        return false;
    }

    const bool idle = c->out.empty();
    c->out.append(line.data(), line.size());
    c->out.push_back('\n');

    // Nếu buffer out rỗng thì thử gửi ngay
    return idle ? write_pending(id) : true;
}

// Hàm này gửi cho mọi client
void UnixServer::broadcast(std::string_view line) {
    std::vector<ClientId> ids;
    ids.reserve(clients_.size());
    for (const auto& kv : clients_) ids.push_back(kv.first);

    for (const ClientId id : ids) send(id, line);
}

void UnixServer::close(ClientId id, const char* reason) {
    const auto it = clients_.find(id);
    if (it == clients_.end()) return;

    EventLoop::instance().remove(it->second->fd);
    ::close(it->second->fd);
    clients_.erase(it);

    if (on_disconnect_) on_disconnect_(id, reason);
}

const PeerCred* UnixServer::peer(ClientId id) const {
    const auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : &it->second->cred;
}

// Con trỏ tới client, nullptr nếu đã bị đóng.
UnixServer::Client* UnixServer::find(ClientId id) {
    const auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : it->second.get();
}

} // namespace sensornode
