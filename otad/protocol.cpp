#include "otad/protocol.h"

#include <nlohmann/json.hpp>

namespace sensornode::ota {

using nlohmann::json;

namespace {

std::string to_line(const json& message) {
    return message.dump(-1, ' ', false, json::error_handler_t::replace);
}

template <typename T>
json or_null(const std::optional<T>& value) {
    return value ? json(*value) : json(nullptr);
}

const char* change_name(OtaChange change) {
    switch (change) {
    case OtaChange::state:     return "state";
    case OtaChange::progress:  return "progress";
    case OtaChange::available: return "available";
    case OtaChange::rollback:  return "rollback";
    }
    return "unknown";
}

json status_to_json(const SystemStatus& status) {
    json errors = json::array();
    for (const auto& e : status.errors) {
        errors.push_back({{"source", e.source}, {"error", e.message}});
    }

    return {
        {"sw_version",   or_null(status.sw_version)},
        {"running_slot", or_null(status.running_slot)},
        {"active_slot",  or_null(status.active_slot)},
        {"ustate",       or_null(status.ustate)},
        {"boot_count",   or_null(status.boot_count)},
        {"boot_limit",   or_null(status.boot_limit)},
        {"errors",       std::move(errors)},
    };
}

json manifest_to_json(const std::optional<Manifest>& manifest) {
    if (!manifest) return nullptr;
    return {
        {"version", manifest->version},
        {"url",     manifest->url},
        {"size",    or_null(manifest->size)},
        {"sha256",  manifest->sha256.empty() ? json(nullptr) : json(manifest->sha256)},
    };
}

json ota_to_json(const Snapshot& snapshot) {
    const bool running = snapshot.state == OtaState::downloading || snapshot.state == OtaState::installing;
    const bool has_percent = running || snapshot.state == OtaState::done || snapshot.state == OtaState::rebooting;

    return {
        {"state",       state_name(snapshot.state)},
        {"percent",     has_percent ? json(snapshot.percent) : json(nullptr)},
        {"url",         snapshot.url.empty() ? json(nullptr) : json(snapshot.url)},
        {"error",       snapshot.error.empty() ? json(nullptr) : json(snapshot.error)},
        {"failed_in",   snapshot.failed_in.empty() ? json(nullptr) : json(snapshot.failed_in)},
        {"source",      snapshot.source.empty() ? json(nullptr) : json(snapshot.source)},
        {"version",     snapshot.version.empty() ? json(nullptr) : json(snapshot.version)},
        {"rolled_back", snapshot.rolled_back.empty() ? json(nullptr) : json(snapshot.rolled_back)},
        {"available",   manifest_to_json(snapshot.available)},
    };
}

Command reject(Command command, OtaError err) {
    command.type  = CommandType::invalid;
    command.error = err;
    return command;
}

} // namespace

Command parse_command(const std::string& line) {
    Command c;
    c.reply = {{"type", "reply"}};

    const json req = json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object()) return reject(std::move(c), OtaError::invalid_json);

    const auto id = req.find("id");
    if (id != req.end()) c.reply["id"] = *id;

    const auto cmd_it = req.find("cmd");
    if (cmd_it == req.end() || !cmd_it->is_string()) return reject(std::move(c), OtaError::missing_cmd);

    const std::string& cmd = cmd_it->get_ref<const std::string&>();
    c.reply["cmd"] = cmd;

    if (cmd == "ping") {
        c.type = CommandType::ping;
    } else if (cmd == "status") {
        c.type = CommandType::status;
    } else if (cmd == "install") {
        if (const auto it = req.find("url"); it != req.end()) {
            if (!it->is_string() || it->get_ref<const std::string&>().empty()) {
                return reject(std::move(c), OtaError::invalid_url);
            }
            c.url = it->get<std::string>();
        }
        if (const auto it = req.find("file"); it != req.end()) {
            if (!it->is_string() || it->get_ref<const std::string&>().empty() || !c.url.empty()) {
                return reject(std::move(c), OtaError::invalid_file);
            }
            c.file = it->get<std::string>();
            if (const auto v = req.find("version"); v != req.end()) {
                if (!v->is_string() || !valid_version(v->get<std::string>())) {
                    return reject(std::move(c), OtaError::invalid_file);
                }
                c.version = v->get<std::string>();
            }
        }
        c.type = CommandType::install;
    } else if (cmd == "check") {
        c.type = CommandType::check;
    } else if (cmd == "reboot") {
        c.type = CommandType::reboot;
    } else if (cmd == "dismiss_rollback") {
        c.type = CommandType::dismiss_rollback;
    } else {
        return reject(std::move(c), OtaError::unknown_command);
    }
    return c;
}

std::string make_reply(const Command& cmd, OtaError err) {
    json reply = cmd.reply;
    reply["ok"] = err == OtaError::none;
    if (err != OtaError::none) reply["error"] = error_name(err);
    return to_line(reply);
}

std::string make_status_reply(const Command& cmd, const Snapshot& ota, const SystemStatus& sys) {
    json reply = cmd.reply;
    reply["ok"]     = true;
    reply["ota"]    = ota_to_json(ota);
    reply["system"] = status_to_json(sys);
    return to_line(reply);
}

std::string make_hello(const Snapshot& ota) {
    return to_line({
        {"type",    "hello"},
        {"daemon",  "otad"},
        {"version", SENSORNODE_VERSION},
        {"ota",     ota_to_json(ota)},
    });
}

std::string make_check_reply(const Command& cmd, const Snapshot& ota, OtaError err) {
    json reply = cmd.reply;
    reply["ok"] = err == OtaError::none;
    if (err != OtaError::none) {
        reply["error"] = error_name(err);
    } else {
        reply["available"] = manifest_to_json(ota.available);
    }
    return to_line(reply);
}

std::string make_system_event(const SystemStatus& sys) {
    return to_line({{"type", "system"}, {"system", status_to_json(sys)}});
}

std::string make_event(OtaChange change, const Snapshot& ota) {
    return to_line({{"type", change_name(change)}, {"ota", ota_to_json(ota)}});
}

} // namespace sensornode::ota
