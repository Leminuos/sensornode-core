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

const std::string kStaticDir = "/usr/share/sensornode-web";

constexpr std::size_t kMaxBody           = 64 * 1024;    // body tối đa của request thường
constexpr std::size_t kMaxSsePending     = 256 * 1024;   // dữ liệu SSE chờ gửi tối đa cho mỗi trình duyệt
constexpr unsigned    kMaxConnections    = 32;
constexpr unsigned    kConnectionTimeout = 60;           // giây

constexpr const char* kJson = "application/json";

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

std::map<std::string, std::string> query_of(MHD_Connection* conn) {
    std::map<std::string, std::string> query;
    MHD_get_connection_values(conn, MHD_GET_ARGUMENT_KIND,
        [](void* out, MHD_ValueKind, const char* key, const char* value) -> MHD_Result {
            static_cast<std::map<std::string, std::string>*>(out)->emplace(key, value ? value : "");
            return MHD_YES;
        }, &query);
    return query;
}

std::int64_t content_length_of(MHD_Connection* conn) {
    const char* value = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, MHD_HTTP_HEADER_CONTENT_LENGTH);
    return value ? std::strtoll(value, nullptr, 10) : -1;
}

} // namespace

struct HttpResponse::State {
    HttpServer*     server = nullptr;
    MHD_Connection* conn   = nullptr;
    bool suspended = false;
    bool ready     = false;
    bool sent      = false;
    int  status    = 500;
    std::string body;
    std::string content_type;
};

/**
 * Dữ liệu riêng của một request
 */
struct HttpServer::RequestContext {
    std::string body;
    bool body_too_big = false;
    bool handled      = false;
    ResponseState response;
    std::unique_ptr<UploadSink> upload;
    bool upload_failed = false; 
    bool upload_done   = false;
};

struct HttpServer::SseClient {
    HttpServer*     server;
    SseId           id;
    MHD_Connection* conn;
    std::string     pending;    // sự kiện chờ gửi
    bool suspended = false;     // connection đang suspend vì hết dữ liệu
    bool overflow  = false;     // client quá chậm, sẽ bị đóng
};

std::string HttpRequest::query_value(const std::string& key, const std::string& fallback) const {
    const auto it = query.find(key);
    return it == query.end() ? fallback : it->second;
}

void HttpResponse::send(int status, std::string body, const char* content_type) {
    if (!state_ || state_->ready) return;
    state_->status       = status;
    state_->body         = std::move(body);
    state_->content_type = content_type;
    state_->ready        = true;
    if (state_->suspended) {
        state_->suspended = false;
        state_->server->resume(state_->conn);
    }
}

void HttpResponse::json(int status, const nlohmann::json& body) {
    send(status, to_body(body), kJson);
}

void HttpResponse::error(int status, const char* code) {
    json(status, {{"error", code}});
}

HttpServer::HttpServer() : mhd_timer_([this](std::uint64_t) { run_mhd(); }) {}

HttpServer::~HttpServer() {
    if (!daemon_) return;
    EventLoop::instance().remove(epoll_fd_);

    // MHD không dừng được khi còn connection bị suspend.
    for (auto& state : suspended_) {
        if (state->conn && state->suspended) {
            state->suspended = false;
            MHD_resume_connection(state->conn);
        }
    }

    for (auto& [id, client] : sse_) {
        if (client->suspended) {
            client->suspended = false;
            MHD_resume_connection(client->conn);
        }
    }

    MHD_stop_daemon(daemon_);
}

void HttpServer::listen(const std::string& bind, int port) {
    if (daemon_) throw std::logic_error("HTTP server is already listening");

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<std::uint16_t>(port));
    if (inet_pton(AF_INET, bind.c_str(), &addr.sin_addr) != 1) {
        throw std::runtime_error("invalid bind address " + bind);
    }

    /* MHD_USE_EPOLL: MHD không tự tạo thread mà quản lý socket bằng một epoll fd riêng,
     * webd đăng ký fd đó vào EventLoop và gọi MHD_run() khi có sự kiện.
     */
    daemon_ = MHD_start_daemon(MHD_USE_EPOLL | MHD_ALLOW_SUSPEND_RESUME | MHD_USE_ERROR_LOG,
                               static_cast<std::uint16_t>(port), nullptr, nullptr,
                               &HttpServer::on_access, this,
                               MHD_OPTION_NOTIFY_COMPLETED, &HttpServer::on_completed, this,
                               MHD_OPTION_SOCK_ADDR, reinterpret_cast<sockaddr*>(&addr),
                               MHD_OPTION_CONNECTION_LIMIT, kMaxConnections,
                               MHD_OPTION_CONNECTION_TIMEOUT, kConnectionTimeout,
                               MHD_OPTION_END);
    if (!daemon_) throw std::runtime_error("cannot start HTTP server on " + bind + ":" + std::to_string(port));

    // Trả về nullptr nếu MHD được build không có epoll.
    const MHD_DaemonInfo* info = MHD_get_daemon_info(daemon_, MHD_DAEMON_INFO_EPOLL_FD);
    if (!info) {
        MHD_stop_daemon(daemon_);
        daemon_ = nullptr;
        throw std::runtime_error("libmicrohttpd has no epoll support");
    }

    epoll_fd_ = info->epoll_fd;
    EventLoop::instance().add(epoll_fd_, EPOLLIN, [this](std::uint32_t) { run_mhd(); });
    run_mhd();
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

/**
 * MHD gọi hàm này nhiều lần cho mỗi request:
 *   1. Lần đầu, mới có header: *con_cls còn nullptr.
 *   2. Mỗi đoạn body: *size > 0. Đặt *size = 0 để báo đã xử lý, nếu không MHD gọi lại với cùng dữ liệu.
 *   3. Đã nhận đủ body: *size == 0. Cũng được gọi lại sau khi connection được resume.
 *
 *  cls          : this của HttpServer, đăng ký trong MHD_start_daemon
 *  url, method  : path và "GET", "POST"…
 *  con_cls      : ô nhớ riêng của request, ở đây giữ RequestContext
 *
 * Giá trị trả về: MHD_YES để tiếp tục, MHD_NO để đóng connection vì có lỗi.
 */
MHD_Result HttpServer::on_access(void* cls, MHD_Connection* conn, const char* url, const char* method,
                                 const char* /*version*/, const char* data, std::size_t* size, void** con_cls) {
    auto* self = static_cast<HttpServer*>(cls);
    auto* ctx  = static_cast<RequestContext*>(*con_cls);
    bool ok = true;

    if (!ctx) {
        ctx = new RequestContext;
        *con_cls = ctx;
        ok = self->on_headers(conn, *ctx, method, url);
    }
    else if (*size > 0) {
        self->on_body(*ctx, data, *size);
        *size = 0;
    }
    else {
        ok = self->on_body_done(conn, *ctx, method, url);
    }

    return ok ? MHD_YES : MHD_NO;
}

/**
 * MHD gọi hàm này mỗi khi một request kết thúc dù là thành công, lỗi, timeout hay client tự ngắt. 
 */
void HttpServer::on_completed(void* cls, MHD_Connection*, void** con_cls, MHD_RequestTerminationCode) {
    auto* self = static_cast<HttpServer*>(cls);
    auto* ctx  = static_cast<RequestContext*>(*con_cls);
    if (!ctx) return;

    if (ctx->upload && !ctx->upload_done) ctx->upload->abort();
    if (ctx->response) {
        auto& v = self->suspended_;
        v.erase(std::remove(v.begin(), v.end(), ctx->response), v.end());
        ctx->response->conn  = nullptr;
        ctx->response->ready = true;   // connection đã đóng, mọi send() sau đó bị bỏ qua
    }

    delete ctx;
    *con_cls = nullptr;
}

bool HttpServer::on_headers(MHD_Connection* conn, RequestContext& ctx, const char* method, const char* url) {
    // Upload được mở ngay khi có header để từ chối sớm trước khi trình duyệt gửi cả file.
    const auto upload = uploads_.find(url);
    if (std::strcmp(method, "POST") == 0 && upload != uploads_.end()) {
        return start_upload(conn, ctx, url, upload->second);
    }

    return true;
}

void HttpServer::on_body(RequestContext& ctx, const char* data, std::size_t size) {
    if (ctx.upload) {
        if (!ctx.upload_failed && !ctx.upload->write(data, size)) ctx.upload_failed = true;
        return;
    }

    if (ctx.body_too_big) return;
    if (ctx.body.size() + size > kMaxBody) {
        ctx.body_too_big = true;
        return;
    }

    ctx.body.append(data, size);
}

bool HttpServer::on_body_done(MHD_Connection* conn, RequestContext& ctx, const char* method, const char* url) {
    if (ctx.handled) return ctx.response ? send_if_ready(conn, *ctx.response) : true;
    ctx.handled = true;

    if (ctx.upload) return finish_upload(conn, ctx);

    if (ctx.body_too_big) return send_error(conn, 413, "bad_request");

    HttpRequest req;
    req.method = method;
    req.path   = url;
    req.query  = query_of(conn);
    req.body   = std::move(ctx.body);
    return handle_request(conn, ctx, req);
}

bool HttpServer::handle_request(MHD_Connection* conn, RequestContext& ctx, const HttpRequest& req) {
    if (req.method == "GET" && req.path == sse_path_ && sse_open_) return open_sse(conn);

    const auto route = routes_.find({req.method, req.path});
    if (route == routes_.end()) {
        const bool is_api = req.path.rfind("/api/", 0) == 0;
        if (!is_api && (req.method == "GET" || req.method == "HEAD")) return serve_static(conn, req.path);
        return send_error(conn, 404, "not_found");
    }

    ctx.response = new_response(conn);
    route->second(req, HttpResponse(ctx.response));
    return send_or_suspend(conn, ctx.response);
}

bool HttpServer::start_upload(MHD_Connection* conn, RequestContext& ctx, const char* url, const UploadOpenHandler& on_open) {
    HttpRequest req;
    req.method         = "POST";
    req.path           = url;
    req.content_length = content_length_of(conn);

    ctx.response = new_response(conn);
    HttpResponse response(ctx.response);
    ctx.upload = on_open(req, response);
    if (ctx.upload) return true;

    ctx.handled = true;
    if (!ctx.response->ready) response.error(500, "upload_failed");
    return send_if_ready(conn, *ctx.response);
}

bool HttpServer::finish_upload(MHD_Connection* conn, RequestContext& ctx) {
    ctx.upload_done = true;
    
    if (ctx.upload_failed) {
        ctx.upload->abort();
        HttpResponse(ctx.response).error(500, "upload_failed");
    }
    else {
        ctx.upload->finish(HttpResponse(ctx.response));
    }

    return send_or_suspend(conn, ctx.response);
}

bool HttpServer::serve_static(MHD_Connection* conn, const std::string& url_path) {
    const std::string path = url_path == "/" ? "/index.html" : url_path;
    if (path.find("..") != std::string::npos || path.find('\0') != std::string::npos) {
        return send_response(conn, 404, "not found\n", "text/plain; charset=utf-8");
    }

    const std::string full = kStaticDir + path;
    const int fd = ::open(full.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat sb{};
    if (fd < 0 || ::fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        if (fd >= 0) ::close(fd);
        return send_response(conn, 404, "not found\n", "text/plain; charset=utf-8");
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

/**
 * MHD gọi hàm này mỗi khi socket gửi được thêm dữ liệu.
 */
ssize_t HttpServer::on_sse_read(void* cls, std::uint64_t, char* buf, std::size_t max) {
    auto* client = static_cast<SseClient*>(cls);
    if (client->overflow) return MHD_CONTENT_READER_END_WITH_ERROR;
    if (client->pending.empty()) {
        client->suspended = true;
        MHD_suspend_connection(client->conn);
        return 0;
    }
    
    const std::size_t n = std::min(max, client->pending.size());
    std::memcpy(buf, client->pending.data(), n);
    client->pending.erase(0, n);
    return static_cast<ssize_t>(n);
}

/**
 * MHD gọi khi luồng SSE kết thúc (trình duyệt đóng tab, lỗi mạng, overflow).
 */
void HttpServer::on_sse_free(void* cls) {
    auto* client = static_cast<SseClient*>(cls);
    SN_LOG_DEBUG("http", "sse closed id=%llu", static_cast<unsigned long long>(client->id));
    client->server->sse_.erase(client->id);
    delete client;
}

/**
 * Mở một luồng SSE cho trình duyệt vừa gọi GET /api/events
 */
bool HttpServer::open_sse(MHD_Connection* conn) {
    auto* client = new SseClient{this, next_sse_++, conn, {}};
    MHD_Response* r = MHD_create_response_from_callback(MHD_SIZE_UNKNOWN, 4096, &HttpServer::on_sse_read, client, &HttpServer::on_sse_free);
    if (!r) {
        delete client;
        return false;
    }

    sse_[client->id] = client;
    MHD_add_response_header(r, "Content-Type", "text/event-stream");
    MHD_add_response_header(r, "Cache-Control", "no-store");
    const bool ok = MHD_queue_response(conn, 200, r) == MHD_YES;
    MHD_destroy_response(r);
    SN_LOG_DEBUG("http", "sse opened id=%llu clients=%zu", static_cast<unsigned long long>(client->id), sse_.size());
    if (ok) sse_open_(client->id);
    return ok;
}

HttpServer::ResponseState HttpServer::new_response(MHD_Connection* conn) {
    auto state    = std::make_shared<HttpResponse::State>();
    state->server = this;
    state->conn   = conn;
    return state;
}

/**
 * Handler trả lời ngay thì gửi luôn. Nếu chưa (đang chờ daemon), suspend connection:
 * MHD ngừng gọi on_access cho tới khi HttpResponse::send() resume nó.
 */
bool HttpServer::send_or_suspend(MHD_Connection* conn, const ResponseState& state) {
    if (state->ready) return send_if_ready(conn, *state);
    state->suspended = true;
    suspended_.push_back(state);
    MHD_suspend_connection(conn);
    return true;
}

bool HttpServer::send_if_ready(MHD_Connection* conn, HttpResponse::State& state) {
    if (!state.ready || state.sent) return true;
    state.sent = true;
    return send_response(conn, state.status, state.body, state.content_type);
}

// Gửi một response nằm trong bộ nhớ (JSON hoặc text).
bool HttpServer::send_response(MHD_Connection* conn, int status, const std::string& body, const std::string& content_type) {
    MHD_Response* r = MHD_create_response_from_buffer(body.size(), const_cast<char*>(body.data()), MHD_RESPMEM_MUST_COPY);
    if (!r) return false;
    MHD_add_response_header(r, "Content-Type", content_type.c_str());
    MHD_add_response_header(r, "Cache-Control", "no-store");
    const bool ok = MHD_queue_response(conn, static_cast<unsigned>(status), r) == MHD_YES;
    MHD_destroy_response(r);
    return ok;
}

bool HttpServer::send_error(MHD_Connection* conn, int status, const char* code) {
    return send_response(conn, status, to_body({{"error", code}}), kJson);
}

void HttpServer::sse_send(SseId id, std::string_view event, const nlohmann::json& data) {
    queue_sse(id, event, to_body(data));
}

void HttpServer::sse_broadcast(std::string_view event, const nlohmann::json& data) {
    /**
     * Không ai listen thì không cần dump JSON
     */
    if (sse_.empty()) return;
    const std::string body = to_body(data);

    std::vector<SseId> ids;
    ids.reserve(sse_.size());
    for (const auto& [id, client] : sse_) ids.push_back(id);
    for (const SseId id : ids) queue_sse(id, event, body);
}

void HttpServer::queue_sse(SseId id, std::string_view event, std::string_view data) {
    const auto it = sse_.find(id);
    if (it == sse_.end()) return;
    SseClient& client = *it->second;
    if (client.overflow) return;

    client.pending.append("event: ").append(event).append("\ndata: ").append(data).append("\n\n");
    if (client.pending.size() > kMaxSsePending) {
        SN_LOG_WARN("http", "sse client too slow, closing id=%llu pending=%zu", static_cast<unsigned long long>(id), client.pending.size());
        client.overflow = true;
        client.pending.clear();
    }

    if (client.suspended) {
        client.suspended = false;
        resume(client.conn);
    }
}

void HttpServer::run_mhd() {
    MHD_run(daemon_);

    MHD_UNSIGNED_LONG_LONG ms = 0;
    if (MHD_get_timeout(daemon_, &ms) == MHD_YES) {
        mhd_timer_.start_oneshot(std::chrono::milliseconds(std::max<MHD_UNSIGNED_LONG_LONG>(ms, 1)));
    }
    else {
        mhd_timer_.stop();
    }
}

void HttpServer::run_mhd_soon() {
    mhd_timer_.start_oneshot(std::chrono::nanoseconds(1));
}

void HttpServer::resume(MHD_Connection* conn) {
    MHD_resume_connection(conn);
    run_mhd_soon();
}

} // namespace sensornode::web
