#include "webd/ipc/daemon_client.h"

#include "common/core/log.h"
#include "common/ipc/socket_paths.h"
#include "common/protocol/rpc.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kTimeoutCheckPeriod = 250ms;

} // namespace

const char* DaemonClient::Reply::describe() const {
    switch (status) {
    case Status::ok:          return "ok";
    case Status::unavailable: return "unavailable";
    case Status::timeout:     return "timeout";
    case Status::rejected:    return error.c_str();
    }
    return "unknown";
}

DaemonClient::DaemonClient(std::string name, const char* socket)
    : name_(std::move(name)),
      client_(socket_path(socket)),
      timeout_timer_([this](std::uint64_t) { check_timeouts(); }) {
    client_.on_line([this](const std::string& line) { on_line(line); });
    client_.on_disconnect([this]() { on_disconnect(); });
}

void DaemonClient::send_request(const std::string& method, json params, ReplyHandler on_reply,
                                std::chrono::milliseconds timeout) {
    const std::int64_t id = next_id_++;
    const std::string request = rpc::to_line(rpc::make_request(id, method, params));

    if (!ready_ || !client_.send(request)) {
        on_reply({Status::unavailable, nullptr, ""});
        return;
    }

    if (pending_.empty()) timeout_timer_.start_periodic(kTimeoutCheckPeriod);
    pending_[id] = {std::move(on_reply), monotonic_now() + timeout};
}

void DaemonClient::get_state(ReplyHandler on_reply, const std::vector<std::string>& sections) {
    json params = json::object();
    if (!sections.empty()) params["sections"] = sections;
    send_request("get_state", std::move(params), std::move(on_reply));
}

void DaemonClient::on_line(const std::string& line) {
    const json msg = json::parse(line, nullptr, false);
    if (!msg.is_object()) {
        SN_LOG_WARN("ipc", "invalid message from %s: %s", name_.c_str(), log::quote(line).c_str());
        return;
    }

    const json type = msg.value("type", json());
    if (type == "response")   on_response(msg);
    else if (type == "event") on_daemon_event(msg);
}

void DaemonClient::on_response(const json& msg) {
    const json id = msg.value("request_id", json());
    if (!id.is_number_integer()) return;

    const json error = msg.value("error", json());
    if (error.is_string()) finish(id, {Status::rejected, nullptr, error});
    else                   finish(id, {Status::ok, msg.value("result", json::object()), ""});
}

void DaemonClient::on_daemon_event(const json& msg) {
    const json event = msg.value("event", json());
    if (!event.is_string()) return;

    if (event == "hello") {
        ready_ = true;
        if (on_ready_) on_ready_();
    }
    else if (on_event_) {
        on_event_(event, msg.value("data", json()));
    }
}

void DaemonClient::on_disconnect() {
    if (!ready_) return;
    ready_ = false;
    SN_LOG_WARN("ipc", "%s went away", name_.c_str());

    while (!pending_.empty()) finish(pending_.begin()->first, {Status::unavailable, nullptr, ""});
    if (on_lost_) on_lost_();
}

void DaemonClient::check_timeouts() {
    std::vector<std::int64_t> expired;
    for (const auto& [id, request] : pending_) {
        if (request.deadline <= monotonic_now()) expired.push_back(id);
    }

    for (const std::int64_t id : expired) {
        SN_LOG_WARN("ipc", "%s did not reply in time id=%lld", name_.c_str(), static_cast<long long>(id));
        finish(id, {Status::timeout, nullptr, ""});
    }

    if (pending_.empty()) timeout_timer_.stop();
}

/**
 * Mọi request đều kết thúc ở đây. Response đến sau khi đã hết giờ thì id không còn trong bảng nên bị bỏ qua.
 */
void DaemonClient::finish(std::int64_t id, const Reply& reply) {
    const auto it = pending_.find(id);
    if (it == pending_.end()) return;

    // Xoá khỏi bảng trước khi gọi, vì handler có thể gửi request tiếp.
    const ReplyHandler on_reply = std::move(it->second.on_reply);
    pending_.erase(it);
    on_reply(reply);
}

} // namespace sensornode::web
