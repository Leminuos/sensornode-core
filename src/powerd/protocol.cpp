#include "powerd/protocol.h"

namespace sensornode::power {

using nlohmann::json;

namespace {

std::string to_line(const json& message) {
    return message.dump(-1, ' ', false, json::error_handler_t::replace);
}

json error_reply(json reply, PowerError err) {
    reply["ok"]    = false;
    reply["error"] = error_name(err);
    return reply;
}

} // namespace

std::string make_hello() {
    return to_line({
        {"type",    "hello"},
        {"daemon",  "powerd"},
        {"version", SENSORNODE_VERSION},
    });
}

std::optional<std::string> handle_command(const std::string& line, json& pending) {
    json reply = {{"type", "reply"}};

    const json req = json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return to_line(error_reply(std::move(reply), PowerError::invalid_json));
    }

    const auto id = req.find("id");
    if (id != req.end()) reply["id"] = *id;

    const auto cmd_it = req.find("cmd");
    if (cmd_it == req.end() || !cmd_it->is_string()) {
        return to_line(error_reply(std::move(reply), PowerError::missing_cmd));
    }

    const std::string& cmd = cmd_it->get_ref<const std::string&>();
    reply["cmd"] = cmd;

    if (cmd == "ping") {
        reply["ok"] = true;
        return to_line(reply);
    }
    if (cmd == "reboot") {
        pending = std::move(reply);
        return std::nullopt;
    }
    return to_line(error_reply(std::move(reply), PowerError::unknown_command));
}

std::string make_reboot_reply(json pending, PowerError err) {
    if (err != PowerError::none) return to_line(error_reply(std::move(pending), err));
    pending["ok"] = true;
    return to_line(pending);
}

} // namespace sensornode::power
