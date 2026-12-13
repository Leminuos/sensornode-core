#include "webd/daemon_link.h"

#include "common/core/log.h"
#include "common/protocol/rpc.h"
#include "common/ipc/socket_paths.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kSweepPeriod = 250ms;

} // namespace

DaemonLink::DaemonLink(std::string name, const char* socket)
    : name_(std::move(name)),
      client_(socket_path(socket)),
      sweep_timer_([this](std::uint64_t) { sweep(); }) {
    client_.on_line([this](const std::string& line) { on_line(line); });
    client_.on_disconnect([this]() {
        const bool was_up = up_;
        up_ = false;
        fail_all(WebError::unavailable);
        if (was_up && on_down_) on_down_();
    });
}

// Gọi một method của daemon và hẹn gọi handler khi có kết quả: response, timeout hoặc disconnect
void DaemonLink::call(const std::string& method, json params, ReplyHandler on_reply, std::chrono::milliseconds timeout) {
    if (!up_) { // Daemon chưa sẵn sàng
        on_reply({WebError::unavailable, nullptr, {}});
        return;
    }
    const std::int64_t id = next_id_++;
    if (!client_.send(rpc::to_line(rpc::make_request(id, method, params)))) {
        on_reply({WebError::unavailable, nullptr, {}});
        return;
    }
    if (pending_.empty()) sweep_timer_.start_periodic(kSweepPeriod);
    pending_[id] = {std::move(on_reply), monotonic_now() + timeout};
}

// Phân loại mỗi dòng nhận từ daemon
void DaemonLink::on_line(const std::string& line) {
    json msg = json::parse(line, nullptr, false);
    if (msg.is_discarded() || !msg.is_object()) {
        SN_LOG_WARN("ipc", "invalid message from %s: %s", name_.c_str(), log::quote(line).c_str());
        return;
    }
    const json type = msg.value("type", json());
    if (type == "response") {
        const auto request_id = msg.find("request_id");
        if (request_id == msg.end() || !request_id->is_number_integer()) return;

        const auto it = pending_.find(request_id->get<std::int64_t>());
        if (it == pending_.end()) return;
        ReplyHandler on_reply = std::move(it->second.on_reply);
        pending_.erase(it);

        if (pending_.empty()) sweep_timer_.stop();
        const json error = msg.value("error", json());
        if (error.is_string()) {
            on_reply({WebError::rejected, nullptr, error.get<std::string>()});
        } else {
            on_reply({WebError::none, msg.value("result", json::object()), {}});
        }
        return;
    }
    if (type != "event") return;

    const json event = msg.value("event", json());
    if (!event.is_string()) return;
    if (event == "hello") up_ = true;
    if (on_event_) on_event_(event.get<std::string>(), msg.value("data", json()));
}

void DaemonLink::sweep() {
    const auto now = monotonic_now();
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second.deadline > now) {
            ++it;
            continue;
        }
        SN_LOG_WARN("ipc", "%s did not reply in time id=%lld", name_.c_str(), static_cast<long long>(it->first));
        ReplyHandler on_reply = std::move(it->second.on_reply);
        it = pending_.erase(it);
        on_reply({WebError::timeout, nullptr, {}});
    }
    if (pending_.empty()) sweep_timer_.stop();
}

void DaemonLink::fail_all(WebError error) {
    auto pending = std::move(pending_);
    pending_.clear();
    sweep_timer_.stop();
    for (auto& [id, p] : pending) p.on_reply({error, nullptr, {}});
}

} // namespace sensornode::web
