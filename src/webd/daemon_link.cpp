#include "webd/daemon_link.h"

#include "common/core/log.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kSweepPeriod = 250ms;

} // namespace

DaemonLink::DaemonLink(EventLoop& loop, std::string name, std::string path)
    : name_(std::move(name)),
      client_(loop, std::move(path)),
      sweep_timer_(loop, [this](std::uint64_t) { sweep(); }) {
    client_.on_line([this](const std::string& line) { on_line(line); });
    client_.on_disconnect([this]() {
        const bool was_up = up_;
        up_ = false;
        fail_all(WebError::unavailable);
        if (was_up && on_down_) on_down_();
    });
}

// Gửi một lệnh tới daemon và hẹn gọi handler khi có kết quả:  reply, timeout hoặc disconnect
void DaemonLink::call(json cmd, ReplyHandler on_reply, std::chrono::milliseconds timeout) {
    if (!up_) { // Daemon chưa sẵn sàng
        on_reply({WebError::unavailable, nullptr, {}});
        return;
    }
    const std::int64_t id = next_id_++;
    cmd["id"] = id;
    if (!client_.send(cmd.dump())) {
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
    const std::string type = msg.value("type", "");
    if (type == "reply") {
        const auto id = msg.find("id");
        if (id == msg.end() || !id->is_number_integer()) return;

        const auto it = pending_.find(id->get<std::int64_t>());
        if (it == pending_.end()) return;
        ReplyHandler on_reply = std::move(it->second.on_reply);
        pending_.erase(it);
        
        if (pending_.empty()) sweep_timer_.stop();
        if (msg.value("ok", false)) {
            on_reply({WebError::none, std::move(msg), {}});
        } else {
            std::string code = msg.value("error", "error");
            on_reply({WebError::rejected, std::move(msg), std::move(code)});
        }
        return;
    }
    if (type == "hello") up_ = true;
    if (on_message_) on_message_(msg);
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
