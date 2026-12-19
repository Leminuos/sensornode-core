#pragma once

#include "common/core/timer.h"

#include <microhttpd.h>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sensornode::web {

struct HttpRequest {
    std::string  method;
    std::string  path;
    std::map<std::string, std::string> query;
    std::string  body;
    std::int64_t content_length = -1;

    std::string query_value(const std::string& key, const std::string& fallback = {}) const;
};

class HttpServer;

class HttpResponse {
public:
    void json(int status, const nlohmann::json& body);
    void error(int status, const char* code);
    void send(int status, std::string body, const char* content_type);

private:
    friend class HttpServer;
    struct State;
    explicit HttpResponse(std::shared_ptr<State> state) : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

struct UploadSink {
    std::function<bool(const char* data, std::size_t size)> write;    // false thì bỏ phần còn lại
    std::function<void(HttpResponse)> finish;                         // đã nhận đủ body
    std::function<void()>      abort;                                 // ghi lỗi hoặc connection đóng giữa chừng
};

class HttpServer {
public:
    using SseId             = std::uint64_t;
    using RouteHandler      = std::function<void(const HttpRequest&, HttpResponse)>;
    using SseOpenHandler    = std::function<void(SseId)>;
    using UploadOpenHandler = std::function<std::unique_ptr<UploadSink>(const HttpRequest&, HttpResponse&)>;

    HttpServer();
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void listen(const std::string& bind = "0.0.0.0", int port = 80);

    void route(const std::string& method, const std::string& path, RouteHandler handler);
    void upload(const std::string& path, UploadOpenHandler on_open);

    void sse(const std::string& path, SseOpenHandler on_open);
    void sse_send(SseId id, std::string_view event, const nlohmann::json& data);
    void sse_broadcast(std::string_view event, const nlohmann::json& data);

private:
    friend class HttpResponse;
    struct RequestContext;
    struct SseClient;
    using ResponseState = std::shared_ptr<HttpResponse::State>;

    // Callback của MHD
    static MHD_Result on_access(void* cls, MHD_Connection* conn, const char* url, const char* method,
                                const char* version, const char* data, std::size_t* size, void** con_cls);
    static void       on_completed(void* cls, MHD_Connection* conn, void** con_cls, MHD_RequestTerminationCode);
    static ssize_t    on_sse_read(void* cls, std::uint64_t pos, char* buf, std::size_t max);
    static void       on_sse_free(void* cls);

    bool on_headers(MHD_Connection* conn, RequestContext& ctx, const char* method, const char* url);
    void on_body(RequestContext& ctx, const char* data, std::size_t size);
    bool on_body_done(MHD_Connection* conn, RequestContext& ctx, const char* method, const char* url);

    bool handle_request(MHD_Connection* conn, RequestContext& ctx, const HttpRequest& req);
    bool start_upload(MHD_Connection* conn, RequestContext& ctx, const char* url, const UploadOpenHandler& on_open);
    bool finish_upload(MHD_Connection* conn, RequestContext& ctx);
    bool serve_static(MHD_Connection* conn, const std::string& url_path);
    bool open_sse(MHD_Connection* conn);
    void queue_sse(SseId id, std::string_view event, std::string_view data);

    ResponseState new_response(MHD_Connection* conn);
    bool send_or_suspend(MHD_Connection* conn, const ResponseState& state);
    bool send_if_ready(MHD_Connection* conn, HttpResponse::State& state);
    bool send_response(MHD_Connection* conn, int status, const std::string& body, const std::string& content_type);
    bool send_error(MHD_Connection* conn, int status, const char* code);

    void run_mhd();
    void run_mhd_soon();
    void resume(MHD_Connection* conn);

    MHD_Daemon* daemon_   = nullptr;
    int         epoll_fd_ = -1;
    Timer       mhd_timer_;

    std::map<std::pair<std::string, std::string>, RouteHandler> routes_;
    std::map<std::string, UploadOpenHandler> uploads_;
    std::string    sse_path_;
    SseOpenHandler sse_open_;
    SseId          next_sse_ = 1;
    std::unordered_map<SseId, SseClient*> sse_;
    std::vector<ResponseState> suspended_;
};

} // namespace sensornode::web
