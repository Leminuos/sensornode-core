#pragma once

#include "common/core/timer.h"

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

struct MHD_Daemon;
struct MHD_Connection;

namespace sensornode {
class EventLoop;
}

namespace sensornode::web {

struct Request {
    std::string method;
    std::string path;
    std::map<std::string, std::string> query;
    std::string body;
    std::int64_t content_length = -1;

    std::string arg(const std::string& key, const std::string& fallback = {}) const;
};

class HttpServer;

class Reply {
public:
    void json(int status, const nlohmann::json& body);
    void error(int status, const char* code);
    void send(int status, std::string body, const char* content_type);

private:
    friend class HttpServer;
    struct State;
    explicit Reply(std::shared_ptr<State> state) : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

struct UploadSink {
    std::function<bool(const char* data, std::size_t size)> write;    // false thì bỏ phần còn lại
    std::function<void(Reply)> finish;                                // đã nhận đủ body
    std::function<void()>      abort;                                 // ghi lỗi hoặc connection đóng giữa chừng
};

class HttpServer {
public:
    struct Options {
        std::string bind            = "0.0.0.0";    // Địa chỉ IPv4 
        int         port            = 80;
        std::string static_dir;                     // Thư mục chứa file của sensornode-web
        std::size_t max_body        = 64 * 1024;    // Body tối đa của request thường
        std::size_t max_sse_pending = 256 * 1024;   // Dữ liệu SSE chờ gửi tối đa cho mỗi trình duyệt
        unsigned    max_connections = 32;           // Số connection đồng thời tối đa
    };

    using SseId             = std::uint64_t;
    using RouteHandler      = std::function<void(const Request&, Reply)>;
    using SseOpenHandler    = std::function<void(SseId)>;
    using UploadOpenHandler = std::function<std::unique_ptr<UploadSink>(const Request&, Reply&)>;

    HttpServer(EventLoop& loop, Options opts);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void route(const std::string& method, const std::string& path, RouteHandler handler);
    void upload(const std::string& path, UploadOpenHandler on_open);   // POST

    void sse(const std::string& path, SseOpenHandler on_open);
    void sse_send(SseId id, std::string_view event, std::string_view data);
    void sse_broadcast(std::string_view event, std::string_view data);
    std::size_t sse_count() const noexcept { return sse_.size(); }

private:
    struct Context;
    struct SseClient;
    struct Callbacks;
    friend struct Callbacks;

    bool dispatch(MHD_Connection* conn, Context& ctx);
    bool serve_static(MHD_Connection* conn, const Request& req);
    bool open_sse(MHD_Connection* conn);
    bool queue(MHD_Connection* conn, int status, const std::string& body, const char* content_type);
    void run();
    void kick();

    EventLoop&  loop_;
    Options     opts_;
    MHD_Daemon* daemon_ = nullptr;
    int         epoll_fd_ = -1;
    Timer       timer_;

    std::map<std::pair<std::string, std::string>, RouteHandler> routes_;
    std::map<std::string, UploadOpenHandler> uploads_;
    std::string sse_path_;
    SseOpenHandler sse_open_;
    SseId       next_sse_ = 1;
    std::unordered_map<SseId, SseClient*> sse_;
    std::vector<std::shared_ptr<Reply::State>> suspended_;

    friend class Reply;
};

} // namespace sensornode::web
