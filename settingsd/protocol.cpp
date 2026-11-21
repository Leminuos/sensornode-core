#include "settingsd/protocol.h"

namespace sensornode::settings {

using nlohmann::json;

namespace {

std::string to_line(const json& message) {
    return message.dump(-1, ' ', false, json::error_handler_t::replace);
}

json error_reply(json reply, SettingsError err) {
    reply["ok"]    = false;
    reply["error"] = error_name(err);
    return reply;
}

constexpr std::size_t kMaxSource = 16;

// Client tự đặt tên mình để client khác biết thay đổi đến từ đâu.
json source_of(const json& req) {
    const auto it = req.find("source");
    if (it == req.end() || !it->is_string() || it->get_ref<const std::string&>().size() > kMaxSource) {
        return nullptr;
    }
    return *it;
}

std::string make_changed(const Store& store, json keys, json source) {
    return to_line({
        {"type",     "changed"},
        {"settings", store.values()},
        {"keys",     std::move(keys)},
        {"source",   std::move(source)},
    });
}

json changed_keys(const json& before, const json& after) {
    json keys = json::array();
    for (const auto& [k, v] : after.items()) {
        const auto it = before.find(k);
        if (it == before.end() || *it != v) keys.push_back(k);
    }
    return keys;
}

} // namespace

std::string make_hello(const Store& store) {
    return to_line({
        {"type",     "hello"},
        {"daemon",   "settingsd"},
        {"version",  SENSORNODE_VERSION},
        {"settings", store.values()},
    });
}

std::string handle_command(const std::string& line, Store& store, std::string& event) {
    event.clear();
    json reply = {{"type", "reply"}};

    const json req = json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return to_line(error_reply(std::move(reply), SettingsError::invalid_json));
    }

    const auto id = req.find("id");
    if (id != req.end()) reply["id"] = *id;

    const auto cmd_it = req.find("cmd");
    if (cmd_it == req.end() || !cmd_it->is_string()) {
        return to_line(error_reply(std::move(reply), SettingsError::missing_cmd));
    }

    const std::string& cmd = cmd_it->get_ref<const std::string&>();
    reply["cmd"] = cmd;

    if (cmd == "ping") {
        reply["ok"] = true;
    } else if (cmd == "set") {
        const auto key   = req.find("key");
        const auto value = req.find("value");
        if (key == req.end() || !key->is_string()) {
            return to_line(error_reply(std::move(reply), SettingsError::unknown_key));
        }
        if (value == req.end()) return to_line(error_reply(std::move(reply), SettingsError::invalid_value));

        const json before = store.values();
        if (const SettingsError err = store.set(key->get<std::string>(), *value); err != SettingsError::none) {
            return to_line(error_reply(std::move(reply), err));
        }
        reply["ok"] = true;
        json keys = changed_keys(before, store.values());
        if (!keys.empty()) event = make_changed(store, std::move(keys), source_of(req));
    } else if (cmd == "reset") {
        const json before = store.values();
        const bool saved  = store.reset();
        json keys = changed_keys(before, store.values());
        if (!keys.empty()) event = make_changed(store, std::move(keys), source_of(req));
        if (!saved) return to_line(error_reply(std::move(reply), SettingsError::save_failed));
        reply["ok"]       = true;
        reply["settings"] = store.values();
    } else {
        return to_line(error_reply(std::move(reply), SettingsError::unknown_command));
    }

    return to_line(reply);
}

} // namespace sensornode::settings
