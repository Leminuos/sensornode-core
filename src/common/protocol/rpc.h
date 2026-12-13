#pragma once

/**
 * RPC (Remote Procedure Call) là cách gọi một hàm nằm ở process khác như gọi hàm bình thường:
 *
 * Khác với gọi hàm thường, client không chờ ngay tại chỗ mà nhận response sau nên mỗi request
 * mang một request_id để ghép với response của nó.
 *
 * Event không phải RPC: daemon tự gửi khi trạng thái đổi, không cần client hỏi.
 */

#include "common/ipc/unix_server.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sensornode {

/**
 * Dựng message theo docs/PROTOCOL.md. Mỗi message là một object JSON trên một dòng
 */
namespace rpc {

/*
    {
        "type":"request",
        "request_id":...,
        "method":...,
        "params":{...}
    }
 */
nlohmann::json make_request(const nlohmann::json& request_id, const std::string& method, const nlohmann::json& params = nlohmann::json::object());

/*
    {
        "type":"response",
        "request_id":...,
        "result":{...}
    }
 */ 
nlohmann::json make_result_response(const nlohmann::json& request_id, const nlohmann::json& result);

/*
    {
        "type":"response",
        "request_id":...,
        "error":"<mã lỗi>"
    }
 */
nlohmann::json make_error_response(const nlohmann::json& request_id, const std::string& error);

/*
    {
        "type":"event",
        "event":...,
        "data":...
    }
*/
nlohmann::json make_event(const std::string& event, const nlohmann::json& data);

/**
 * Một dòng JSON
 **/
std::string to_line(const nlohmann::json& message);

} // namespace rpc

struct RpcRequest {
    UnixServer::ClientId client = 0;
    nlohmann::json       request_id;
    std::string          method;
    nlohmann::json       params = nlohmann::json::object();
};

struct RpcResponse {
    nlohmann::json result = nlohmann::json::object();
    std::string    error;   // mã lỗi, rỗng nghĩa là thành công

    static RpcResponse ok(nlohmann::json result = nlohmann::json::object()) {
        return {
            std::move(result),
            {}
        };
    }

    static RpcResponse fail(std::string error) {
        return {
            nlohmann::json::object(),
            std::move(error)
        };
    }
};

/**
 * Server của một daemon theo docs/PROTOCOL.md, chạy trên UnixServer.
 *
 * Server tự làm các phần common:
 *  - gửi event hello khi client kết nối,
 *  - kiểm tra request và trả lỗi parse_error, invalid_request, unknown_method
 *
 * Daemon đăng ký method riêng bằng add_method(). Handler phải gọi send_response() cho
 * mỗi request: gọi ngay trong handler hoặc gọi sau đó nếu kết quả đến muộn (ví dụ chờ
 * một process chạy xong). Trong lúc chưa có response, request khác dùng cùng request_id
 * trên kết nối đó bị từ chối với invalid_request.
 */
class RpcServer {
public:
    using MethodHandler = std::function<void(const RpcRequest& request)>;
    using StateHandler   = std::function<nlohmann::json()>;

    RpcServer(std::string daemon_name, std::string socket_path);

    RpcServer(const RpcServer&) = delete;
    RpcServer& operator=(const RpcServer&) = delete;

    void add_method(const std::string& name, MethodHandler handler);
    void add_state(const std::string& name, StateHandler reader);

    void send_response(const RpcRequest& request, const RpcResponse& response);
    void send_event(const std::string& name, const nlohmann::json& data);
    void send_state_event(const std::string& name);

    const PeerCred* peer(UnixServer::ClientId client) const { return server_.peer(client); }

private:
    void on_line(UnixServer::ClientId client, const std::string& line);
    bool parse_request(UnixServer::ClientId client, const std::string& line, RpcRequest& request);
    void handle_get_state(const RpcRequest& request);
    void write_response(UnixServer::ClientId client, const nlohmann::json& request_id, const RpcResponse& response);

    static nlohmann::json get_request_id(const nlohmann::json& message);

    std::string daemon_name_;
    UnixServer  server_;

    std::map<std::string, MethodHandler>              methods_;
    std::vector<std::pair<std::string, StateHandler>> states_;

    /**
     * request_id (dạng chuỗi JSON) của các request đã nhận nhưng chưa có response, theo từng client.
     */
    std::map<UnixServer::ClientId, std::set<std::string>> pending_ids_;
};

} // namespace sensornode
