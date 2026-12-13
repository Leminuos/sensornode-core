#include "common/protocol/rpc.h"

#include "common/core/log.h"

#include <cinttypes>
#include <cstdint>

namespace sensornode {

using nlohmann::json;

namespace rpc {

json make_request(const json& request_id, const std::string& method, const json& params) {
    return {
        {"type", "request"},
        {"request_id", request_id},
        {"method", method},
        {"params", params}
    };
}

json make_result_response(const json& request_id, const json& result) {
    return {
        {"type", "response"},
        {"request_id", request_id},
        {"result", result}
    };
}

json make_error_response(const json& request_id, const std::string& error) {
    return {
        {"type", "response"},
        {"request_id", request_id},
        {"error", error}
    };
}

json make_event(const std::string& event, const json& data) {
    return {
        {"type", "event"},
        {"event", event},
        {"data", data}
    };
}

std::string to_line(const json& message) {
    return message.dump(-1, ' ', false, json::error_handler_t::replace);
}

} // namespace rpc

namespace {

constexpr std::int64_t kMaxNumericId = 2147483647;
constexpr std::size_t  kMaxStringId  = 64;

} // namespace

RpcServer::RpcServer(std::string daemon_name, std::string socket_path)
    : daemon_name_(std::move(daemon_name))
    , server_(std::move(socket_path))
{
    add_method("ping", [this](const RpcRequest& request) { send_response(request, RpcResponse::ok()); });
    add_method("get_state", [this](const RpcRequest& request) { handle_get_state(request); });

    server_.on_connect([this](UnixServer::ClientId client, const PeerCred& peer) {
        SN_LOG_INFO("ipc", "client connected cid=%" PRIu64 " pid=%d uid=%d gid=%d", client,
                    static_cast<int>(peer.pid), static_cast<int>(peer.uid), static_cast<int>(peer.gid));

        const json hello = {
            {"daemon", daemon_name_},
            {"version", SENSORNODE_VERSION}
        };

        server_.send(client, rpc::to_line(rpc::make_event("hello", hello)));
        return true;
    });

    server_.on_disconnect([this](UnixServer::ClientId client, const char* reason) {
        SN_LOG_INFO("ipc", "client disconnected: %s cid=%" PRIu64, reason, client);
        pending_ids_.erase(client);
    });

    server_.on_line([this](UnixServer::ClientId client, const std::string& line) { on_line(client, line); });
}

void RpcServer::add_method(const std::string& name, MethodHandler handler) {
    methods_[name] = std::move(handler);
}

void RpcServer::add_state(const std::string& name, StateHandler handler) {
    states_.emplace_back(name, std::move(handler));
}

void RpcServer::send_response(const RpcRequest& request, const RpcResponse& response) {
    const auto it = pending_ids_.find(request.client);
    if (it != pending_ids_.end()) it->second.erase(request.request_id.dump());

    write_response(request.client, request.request_id, response);
}

/**
 * Gửi event tới mọi client đang kết nối.
 **/
void RpcServer::send_event(const std::string& event, const json& data) {
    server_.broadcast(rpc::to_line(rpc::make_event(event, data)));
}

/**
 * Gửi event mang giá trị hiện tại của state, dùng khi state đó vừa đổi.
 **/
void RpcServer::send_state_event(const std::string& state) {
    for (const auto& [name, handler] : states_) {
        if (name == state) {
            send_event(name, handler());
            return;
        }
    }
}

void RpcServer::write_response(UnixServer::ClientId client, const json& request_id, const RpcResponse& response) {
    if (!response.error.empty()) {
        SN_LOG_INFO("ipc", "request failed cid=%" PRIu64 " request_id=%s error=%s", client,
                    request_id.dump().c_str(), response.error.c_str());
    }

    const json message = response.error.empty()
                       ? rpc::make_result_response(request_id, response.result)
                       : rpc::make_error_response(request_id, response.error);
    server_.send(client, rpc::to_line(message));
}

void RpcServer::on_line(UnixServer::ClientId client, const std::string& line) {
    SN_LOG_DEBUG("ipc", "line received cid=%" PRIu64 " line=%s", client, log::quote(line).c_str());

    RpcRequest request;
    if (!parse_request(client, line, request)) return;

    const auto handler = methods_.find(request.method);
    if (handler == methods_.end()) {
        write_response(client, request.request_id, RpcResponse::fail("unknown_method"));
        return;
    }

    pending_ids_[client].insert(request.request_id.dump());
    handler->second(request);
}

json RpcServer::get_request_id(const json& message) {
    const json request_id = message.value("request_id", json());

    if (request_id.is_number_unsigned()) {
        if (request_id.get<std::uint64_t>() <= static_cast<std::uint64_t>(kMaxNumericId)) return request_id;
    }
    
    if (request_id.is_number_integer()) {
        const std::int64_t value = request_id.get<std::int64_t>();
        if (value >= 0 && value <= kMaxNumericId) return request_id;
    }
    
    if (request_id.is_string()) {
        const std::size_t length = request_id.get_ref<const std::string&>().size();
        if (length >= 1 && length <= kMaxStringId) return request_id;
    }

    return nullptr;
}

/**
 * Kiểm tra lần lượt từng field của request
 */
bool RpcServer::parse_request(UnixServer::ClientId client, const std::string& line, RpcRequest& request) {
    const json message = json::parse(line, nullptr, false);
    if (message.is_discarded() || !message.is_object()) {
        write_response(client, nullptr, RpcResponse::fail("parse_error"));
        return false;
    }

    const json request_id = get_request_id(message);

    if (message.value("type", json()) != "request") {
        write_response(client, request_id, RpcResponse::fail("invalid_request"));
        return false;
    }

    if (request_id.is_null()) {
        write_response(client, nullptr, RpcResponse::fail("invalid_request"));
        return false;
    }

    const json method = message.value("method", json());
    if (!method.is_string()) {
        write_response(client, request_id, RpcResponse::fail("invalid_request"));
        return false;
    }

    const json params = message.value("params", json::object());
    if (!params.is_object()) {
        write_response(client, request_id, RpcResponse::fail("invalid_request"));
        return false;
    }

    const auto pending = pending_ids_.find(client);
    if (pending != pending_ids_.end() && pending->second.count(request_id.dump()) > 0) {
        write_response(client, request_id, RpcResponse::fail("invalid_request"));
        return false;
    }

    request.client     = client;
    request.request_id = request_id;
    request.method     = method.get<std::string>();
    request.params     = params;
    return true;
}

void RpcServer::handle_get_state(const RpcRequest& request) {
    const json selected = request.params.value("sections", json());

    if (!selected.is_null()) {
        if (!selected.is_array() || selected.empty()) {
            send_response(request, RpcResponse::fail("invalid_params"));
            return;
        }

        for (const json& name : selected) {
            bool known = false;
            for (const auto& state : states_) {
                if (name == state.first) known = true;
            }
            
            if (!known) {
                send_response(request, RpcResponse::fail("invalid_params"));
                return;
            }
        }
    }

    json result = json::object();
    for (const auto& [name, handler] : states_) {
        bool wanted = selected.is_null();
        for (const json& selected_name : selected) {
            if (selected_name == name) wanted = true;
        }

        if (wanted) result[name] = handler();
    }

    send_response(request, RpcResponse::ok(std::move(result)));
}

} // namespace sensornode
