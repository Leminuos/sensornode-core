#include "webd/model/settings_model.h"

#include "common/ipc/socket_paths.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

constexpr const char* kSource = "web";  // source trong event settings, để client nhận ra thay đổi từ web

struct KeyName {
    const char* core;
    const char* web;
};

constexpr KeyName kKeys[] = {
    {"brightness",       "brightness"},
    {"auto_mode",        "auto_mode"},
    {"temperature_unit", "unit"},
    {"language",         "language"},
    {"location",         "city"},
    {"timezone",         "timezone"},
    {"auto_dim_min",     "dim"},
};

const char* web_key(const std::string& core) {
    for (const KeyName& key : kKeys) {
        if (core == key.core) return key.web;
    }
    return nullptr;
}

json dim_to_web(const json& minutes) {
    if (!minutes.is_number_integer()) return nullptr;
    const int count = minutes.get<int>();
    return count <= 0 ? std::string("off") : std::to_string(count) + "m";
}

json dim_to_core(const json& web_value) {
    if (web_value == "off") return 0;
    if (web_value == "1m")  return 1;
    if (web_value == "5m")  return 5;
    if (web_value == "15m") return 15;
    return nullptr;
}

} // namespace

SettingsModel::SettingsModel() : client_("settingsd", kSettingsSocket) {
    client_.on_ready([this]() { load_state(); });
    client_.on_event([this](const std::string& event, const json& data) { on_event(event, data); });
    client_.on_lost([this]() { on_reload_(); });
}

void SettingsModel::set_many(const json& values, ReplyHandler on_reply) {
    const auto on_done = [this, values, on_reply](const DaemonClient::Reply& reply) {
        if (reply.ok() && values_.is_object()) values_.update(values);
        on_reply(reply);
    };
    client_.send_request("set_many", {{"values", values}, {"source", kSource}}, on_done);
}

void SettingsModel::reset(ReplyHandler on_reply) {
    const auto on_done = [this, on_reply](const DaemonClient::Reply& reply) {
        if (reply.ok()) values_ = reply.result.value("values", values_);
        on_reply(reply);
    };
    client_.send_request("reset", {{"source", kSource}}, on_done);
}

void SettingsModel::load_state() {
    client_.get_state([this](const DaemonClient::Reply& reply) {
        const json section = reply.ok() ? reply.result.value("settings", json()) : json();
        if (section.is_object()) values_ = section.value("values", json());
        on_reload_();
    }, {"settings"});
}

void SettingsModel::on_event(const std::string& event, const json& data) {
    if (event != "settings" || !data.is_object()) return;
    const json values = data.value("values", json());
    if (!values.is_object()) return;

    json changed = json::array();
    for (const auto& [key, value] : values.items()) {
        const char* web = web_key(key);
        if (web && value != this->value(key)) changed.push_back(web);
    }
    values_ = values;
    if (changed.empty()) return;

    on_change_("settings", {
        {"settings", to_web()},
        {"changed",  changed},
        {"source",   data.value("source", json())},
    });
}

json SettingsModel::value(const std::string& key) const {
    return values_.is_object() ? values_.value(key, json()) : json();
}

json SettingsModel::to_web() const {
    if (!values_.is_object()) return nullptr;
    json out = json::object();
    for (const auto& [key, value] : values_.items()) {
        const char* web = web_key(key);
        if (!web) continue;
        out[web] = key == "auto_dim_min" ? dim_to_web(value) : value;
    }
    return out;
}

const char* SettingsModel::core_key(const std::string& web) {
    for (const KeyName& key : kKeys) {
        if (web == key.web) return key.core;
    }
    return nullptr;
}

json SettingsModel::core_value(const std::string& web_key, const json& value) {
    return web_key == "dim" ? dim_to_core(value) : value;
}

} // namespace sensornode::web
