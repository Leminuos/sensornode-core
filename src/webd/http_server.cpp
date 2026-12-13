/* Thư viện libmicrohttpd:
 * libmicrohttpd là một HTTP server nhẹ để nhúng vào ứng dụng.
 *
 * SSE (Server Sent Events):
 * SSE là cách server đẩy dữ liệu liên tục xuống client qua một kết nối HTTP luôn mở. 
 */

#include "webd/http_server.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <microhttpd.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace sensornode::web {

namespace {

// File của sensornode-web.
const std::string kStaticDir = "/usr/share/sensornode-web";

const char* content_type_of(const std::string& path) {
    static const std::pair<const char*, const char*> kTypes[] = {
        {".html", "text/html; charset=utf-8"},
        {".css",  "text/css; charset=utf-8"},
        {".js",   "text/javascript; charset=utf-8"},
        {".svg",  "image/svg+xml"},
        {".json", "application/json"},
        {".png",  "image/png"},
        {".ico",  "image/x-icon"},
    };
    for (const auto& [ext, type] : kTypes) {
        const std::size_t n = std::strlen(ext);
        if (path.size() > n && path.compare(path.size() - n, n, ext) == 0) return type;
    }
    return "application/octet-stream";
}

std::string to_body(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace

struct Reply::State {
    HttpServer*     server = nullptr;
    MHD_Connection* conn   = nullptr;
    bool suspended = false;
    bool ready     = false;
    bool sent      = false;
    int  status    = 500;
    std::string body;
    const char* content_type = "application/json";
};

struct HttpServer::Context {
    std::string body;
    bool too_big    = false;
    bool dispatched = false;
    std::shared_ptr<Reply::State> reply;
    std::unique_ptr<UploadSink> sink;
    bool sink_failed = false;
    bool sink_done   = false;
};

struct HttpServer::SseClient {
    HttpServer*     server;
    SseId           id;
    MHD_Connection* conn;
    std::string     pending;    // sự kiện chờ gửi
    bool suspended = false;     // connection đang suspend vì hết dữ liệu
    bool overflow  = false;     // client quá chậm, sẽ bị đóng
};

std::string Request::arg(const std::string& key, const std::string& fallback) const {
    const auto it = query.find(key);
    return it == query.end() ? fallback : it->second;
}

void Reply::send(int status, std::string body, const char* content_type) {
    if (!state_ || state_->ready) return;
    state_->status       = status;
    state_->body         = std::move(body);
    state_->content_type = content_type;
    state_->ready        = true;
    if (state_->suspended) {
        state_->suspended = false;
        MHD_resume_connection(state_->conn);
        state_->server->kick();
    }
}

void Reply::json(int status, const nlohmann::json& body) {
    send(status, to_body(body), "application/json");
}

void Reply::error(int status, const char* code) {
    json(status, {{"error", code}});
}

struct HttpServer::Callbacks {
    /* Callback MHD gọi cho mọi giai đoạn của mọi request
     * 
     *  cls          : con trỏ user đăng ký lúc khởi động. Ở đây là this của HttpServer
     *  conn         : Connection
     *  url          : path
     *  method       : "GET", "POST"…
     *  version      : "HTTP/1.1"
     *  upload       : Con trỏ tới đoạn body vừa nhận
     *  upload_size  : Độ dài body. Đặt về 0 để báo đã xử lý đoạn body, nếu không đặt thì
     *                 MHD hiểu là chưa xử lý và gọi lại với cùng dữ liệu. 
     *  con_cls      : Ô nhớ riêng của request
     * 
     * Giá trị trả về: MHD_YES để tiếp tục, MHD_NO để đóng connection vì có lỗi.
     * 
     */
    static MHD_Result access(void* cls, MHD_Connection* conn, const char* url, const char* method,
                             const char* /*version*/, const char* upload, std::size_t* upload_size,
                             void** con_cls) {
        /* Giai đoạn 1: lần gọi đầu, nhận header */
        auto* self = static_cast<HttpServer*>(cls);
        auto* ctx  = static_cast<Context*>(*con_cls);
        if (!ctx) {
            // Tạo Context và gắn vào request.
            ctx = new Context;
            *con_cls = ctx;
            const auto up = self->uploads_.find(url);
            if (std::strcmp(method, "POST") == 0 && up != self->uploads_.end()) {
                return open_upload(self, conn, *ctx, url, up->second) ? MHD_YES : MHD_NO;
            }
            return MHD_YES;
        }

        /* Giai đoạn 2: nhận từng đoạn body */
        if (*upload_size > 0) {
            if (ctx->sink) {
                if (!ctx->sink_failed && !ctx->sink->write(upload, *upload_size)) ctx->sink_failed = true;
            } else if (ctx->body.size() + *upload_size > self->opts_.max_body) {
                ctx->too_big = true; // Nếu vượt 64 KB, chỉ đánh dấu và ngừng gom
            } else {
                ctx->body.append(upload, *upload_size);
            }
            *upload_size = 0;
            return MHD_YES;
        }

        /* Giai đoạn 3: nhận đủ body, xử lý route và trả lời */
        if (ctx->reply && ctx->reply->ready && !ctx->reply->sent) {
            ctx->reply->sent = true;
            const auto& r = *ctx->reply;
            return self->queue(conn, r.status, r.body, r.content_type) ? MHD_YES : MHD_NO;
        }
        if (ctx->dispatched) return MHD_YES;
        ctx->dispatched = true;

        if (ctx->sink) {
            ctx->sink_done = true;
            if (ctx->sink_failed) {
                ctx->sink->abort();
                Reply(ctx->reply).error(500, "upload_failed");
            } else {
                ctx->sink->finish(Reply(ctx->reply));
            }
            return wait_or_queue(self, conn, ctx->reply);
        }

        Request req;
        req.method = method;
        req.path   = url;
        req.body   = std::move(ctx->body);
        MHD_get_connection_values(conn, MHD_GET_ARGUMENT_KIND,
            [](void* query, MHD_ValueKind, const char* key, const char* value) -> MHD_Result {
                static_cast<std::map<std::string, std::string>*>(query)->emplace(key, value ? value : "");
                return MHD_YES;
            }, &req.query);

        // Body quá lớn: 413 Payload Too Large.
        if (ctx->too_big) {
            return self->queue(conn, 413, to_body({{"error", "bad_request"}}), "application/json") ? MHD_YES : MHD_NO;
        }
        
        // Mở SSE
        if (req.method == "GET" && req.path == self->sse_path_ && self->sse_open_) {
            return self->open_sse(conn) ? MHD_YES : MHD_NO;
        }

        const auto it = self->routes_.find({req.method, req.path});
        if (it == self->routes_.end()) {
            if (req.path.rfind("/api/", 0) != 0 && (req.method == "GET" || req.method == "HEAD")) {
                return self->serve_static(conn, req) ? MHD_YES : MHD_NO;
            }
            return self->queue(conn, 404, to_body({{"error", "not_found"}}), "application/json") ? MHD_YES : MHD_NO;
        }

        // Route match thì gọi handler
        auto st    = std::make_shared<Reply::State>();
        st->server = self;
        st->conn   = conn;
        ctx->reply = st;
        it->second(req, Reply(st)); // chạy handler
        return wait_or_queue(self, conn, st);
    }

    // Sau khi handler chạy, gửi ngay nếu đã có response, hoặc suspend connection để chờ. Đây
    static MHD_Result wait_or_queue(HttpServer* self, MHD_Connection* conn,
                                    const std::shared_ptr<Reply::State>& state) {
        if (state->ready) {
            state->sent = true;
            return self->queue(conn, state->status, state->body, state->content_type) ? MHD_YES : MHD_NO;
        }
        state->suspended = true;
        self->suspended_.push_back(state);
        MHD_suspend_connection(conn);
        return MHD_YES;
    }

    static bool open_upload(HttpServer* self, MHD_Connection* conn, Context& ctx, const char* url,
                            const UploadOpenHandler& on_open) {
        Request req;
        req.method = "POST";
        req.path   = url;
        if (const char* len = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, MHD_HTTP_HEADER_CONTENT_LENGTH)) {
            req.content_length = std::strtoll(len, nullptr, 10);
        }
        auto st    = std::make_shared<Reply::State>();
        st->server = self;
        st->conn   = conn;
        ctx.reply  = st;
        Reply reply(st);
        ctx.sink = on_open(req, reply);
        if (ctx.sink) return true;
        // Từ chối ngay khi mới có header, phần body còn lại bị bỏ qua.
        ctx.dispatched = true;
        if (!st->ready) reply.error(500, "upload_failed");
        st->sent = true;
        return self->queue(conn, st->status, st->body, st->content_type);
    }

    // MHD gọi hàm này mỗi khi một request kết thúc, dù là thành công, lỗi, timeout hay client tự ngắt.
    static void completed(void* cls, MHD_Connection*, void** con_cls, MHD_RequestTerminationCode) {
        auto* self = static_cast<HttpServer*>(cls);
        auto* ctx  = static_cast<Context*>(*con_cls);
        if (!ctx) return;
        if (ctx->sink && !ctx->sink_done) ctx->sink->abort();
        if (ctx->reply) {
            auto& v = self->suspended_;
            v.erase(std::remove(v.begin(), v.end(), ctx->reply), v.end());
            ctx->reply->conn  = nullptr;
            ctx->reply->ready = true;   // connection đã đóng, mọi send() sau đó bị bỏ qua
        }
        delete ctx;
        *con_cls = nullptr;
    }

    // MHD gọi hàm này mỗi khi socket gửi được thêm dữ liệu. 
    static ssize_t sse_read(void* cls, std::uint64_t, char* buf, std::size_t max) {
        auto* c = static_cast<SseClient*>(cls);
        if (c->overflow) return MHD_CONTENT_READER_END_WITH_ERROR;
        if (c->pending.empty()) {
            c->suspended = true;
            MHD_suspend_connection(c->conn);
            return 0;
        }
        const std::size_t n = std::min(max, c->pending.size());
        std::memcpy(buf, c->pending.data(), n);
        c->pending.erase(0, n);
        return static_cast<ssize_t>(n);
    }

    // MHD gọi khi luồng SSE kết thúc (trình duyệt đóng tab, lỗi mạng, overflow).
    static void sse_free(void* cls) {
        auto* c = static_cast<SseClient*>(cls);
        SN_LOG_DEBUG("http", "sse closed id=%llu", static_cast<unsigned long long>(c->id));
        c->server->sse_.erase(c->id);
        delete c;
    }
};

HttpServer::HttpServer(Options opts)
    : opts_(std::move(opts)), timer_([this](std::uint64_t) { run(); }) {
    
    // Tạo địa chỉ IPv4 để bind
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<std::uint16_t>(opts_.port));
    if (inet_pton(AF_INET, opts_.bind.c_str(), &addr.sin_addr) != 1) {
        throw std::runtime_error("invalid bind address " + opts_.bind);
    }

    // Khởi tạo daemon ở chế độ external epoll. Lúc này, MHD dùng một epoll fd riêng để quản lý các socket của nó.
    daemon_ = MHD_start_daemon(MHD_USE_EPOLL | MHD_ALLOW_SUSPEND_RESUME | MHD_USE_ERROR_LOG,
                               static_cast<std::uint16_t>(opts_.port), nullptr, nullptr,
                               &Callbacks::access, this,  // Access handler và con trỏ user
                               MHD_OPTION_NOTIFY_COMPLETED, &Callbacks::completed, this,
                               MHD_OPTION_SOCK_ADDR, reinterpret_cast<sockaddr*>(&addr),
                               MHD_OPTION_CONNECTION_LIMIT, opts_.max_connections,
                               MHD_OPTION_CONNECTION_TIMEOUT, 60u,
                               MHD_OPTION_END);
    if (!daemon_) throw std::runtime_error("cannot start HTTP server on " + opts_.bind + ":" + std::to_string(opts_.port));

    /* Đọc thông tin của daemon. Với MHD_DAEMON_INFO_EPOLL_FD, nó trả epoll fd nội bộ.
     * Trả về nullptr nếu MHD được build không có epoll.
     */
    const MHD_DaemonInfo* info = MHD_get_daemon_info(daemon_, MHD_DAEMON_INFO_EPOLL_FD);
    if (!info) {
        MHD_stop_daemon(daemon_);
        throw std::runtime_error("libmicrohttpd has no epoll support");
    }

    // Đăng ký epoll fd của MHD vào EventLoop
    epoll_fd_ = info->epoll_fd;
    EventLoop::instance().add(epoll_fd_, EPOLLIN, [this](std::uint32_t) { run(); });
    run();
}

HttpServer::~HttpServer() {
    EventLoop::instance().remove(epoll_fd_);
    // MHD không dừng được khi còn connection bị suspend.
    for (auto& st : suspended_) {
        if (st->conn && st->suspended) {
            st->suspended = false;
            MHD_resume_connection(st->conn);
        }
    }
    for (auto& [id, c] : sse_) {
        if (c->suspended) {
            c->suspended = false;
            MHD_resume_connection(c->conn);
        }
    }
    MHD_stop_daemon(daemon_);
}

void HttpServer::route(const std::string& method, const std::string& path, RouteHandler handler) {
    routes_[{method, path}] = std::move(handler);
}

void HttpServer::upload(const std::string& path, UploadOpenHandler on_open) {
    uploads_[path] = std::move(on_open);
}

void HttpServer::sse(const std::string& path, SseOpenHandler on_open) {
    sse_path_ = path;
    sse_open_ = std::move(on_open);
}

void HttpServer::sse_send(SseId id, std::string_view event, std::string_view data) {
    const auto it = sse_.find(id);
    if (it == sse_.end()) return;
    SseClient& c = *it->second;
    if (c.overflow) return;

    c.pending.append("event: ").append(event).append("\ndata: ").append(data).append("\n\n");
    if (c.pending.size() > opts_.max_sse_pending) {
        SN_LOG_WARN("http", "sse client too slow, closing id=%llu pending=%zu",
                    static_cast<unsigned long long>(id), c.pending.size());
        c.overflow = true;
        c.pending.clear();
    }
    if (c.suspended) {
        c.suspended = false;
        MHD_resume_connection(c.conn);
        kick();
    }
}

// Gửi một sự kiện cho mọi client. 
void HttpServer::sse_broadcast(std::string_view event, std::string_view data) {
    std::vector<SseId> ids;
    ids.reserve(sse_.size());
    for (const auto& [id, c] : sse_) ids.push_back(id);
    for (const SseId id : ids) sse_send(id, event, data);
}

// Mở một luồng SSE cho trình duyệt vừa gọi GET /api/events
bool HttpServer::open_sse(MHD_Connection* conn) {
    auto* c = new SseClient{this, next_sse_++, conn, {}};
    MHD_Response* r = MHD_create_response_from_callback(MHD_SIZE_UNKNOWN, 4096, &Callbacks::sse_read, c, &Callbacks::sse_free);
    if (!r) {
        delete c;
        return false;
    }
    sse_[c->id] = c;
    MHD_add_response_header(r, "Content-Type", "text/event-stream");
    MHD_add_response_header(r, "Cache-Control", "no-store");
    const bool ok = MHD_queue_response(conn, 200, r) == MHD_YES;
    MHD_destroy_response(r);
    SN_LOG_DEBUG("http", "sse opened id=%llu clients=%zu", static_cast<unsigned long long>(c->id), sse_.size());
    if (ok && sse_open_) sse_open_(c->id);
    return ok;
}

// Trả file của giao diện web (HTML/JS/CSS) từ kStaticDir và chặn truy cập ra ngoài thư mục đó.
bool HttpServer::serve_static(MHD_Connection* conn, const Request& req) {
    std::string path = req.path == "/" ? "/index.html" : req.path;
    if (path.find("..") != std::string::npos || path.find('\0') != std::string::npos) {
        return queue(conn, 404, "not found\n", "text/plain; charset=utf-8");
    }
    const std::string full = kStaticDir + path;
    const int fd = ::open(full.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat sb{};
    if (fd < 0 || ::fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        if (fd >= 0) ::close(fd);
        return queue(conn, 404, "not found\n", "text/plain; charset=utf-8");
    }
    MHD_Response* r = MHD_create_response_from_fd(static_cast<std::uint64_t>(sb.st_size), fd);
    if (!r) {
        ::close(fd);
        return false;
    }
    MHD_add_response_header(r, "Content-Type", content_type_of(path));
    MHD_add_response_header(r, "Cache-Control", "no-cache");
    const bool ok = MHD_queue_response(conn, 200, r) == MHD_YES;
    MHD_destroy_response(r);
    return ok;
}

// Helper gửi một response nằm trong bộ nhớ (JSON hoặc text)
bool HttpServer::queue(MHD_Connection* conn, int status, const std::string& body, const char* content_type) {
    MHD_Response* r = MHD_create_response_from_buffer(body.size(), const_cast<char*>(body.data()),
                                                      MHD_RESPMEM_MUST_COPY);
    if (!r) return false;
    MHD_add_response_header(r, "Content-Type", content_type);
    MHD_add_response_header(r, "Cache-Control", "no-store");
    const bool ok = MHD_queue_response(conn, static_cast<unsigned>(status), r) == MHD_YES;
    MHD_destroy_response(r);
    return ok;
}

void HttpServer::run() {
    // Ở chế độ external, ứng dụng phải gọi hàm này mỗi khi epoll fd báo sự kiện.
    MHD_run(daemon_);

    MHD_UNSIGNED_LONG_LONG ms = 0;
    if (MHD_get_timeout(daemon_, &ms) == MHD_YES) {
        timer_.start_oneshot(std::chrono::milliseconds(std::max<MHD_UNSIGNED_LONG_LONG>(ms, 1)));
    } else {
        timer_.stop();
    }
}

// Resume từ ngoài MHD_run: gọi lại MHD_run sớm nhất có thể để connection được xử lý tiếp.
void HttpServer::kick() {
    timer_.start_oneshot(std::chrono::nanoseconds(1));
}

} // namespace sensornode::web
