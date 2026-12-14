#include "webd/web_format.h"

namespace sensornode::web {

using nlohmann::json;

const std::pair<const char*, const char*> WebFormat::kSettingKeys[] = {
    {"brightness",       "brightness"},
    {"auto_mode",        "auto_mode"},
    {"temperature_unit", "unit"},
    {"language",         "language"},
    {"location",         "city"},
    {"timezone",         "timezone"},
    {"auto_dim_min",     "dim"},
};

const char* WebFormat::web_setting_key(const std::string& core) {
    for (const auto& [c, w] : kSettingKeys) {
        if (core == c) return w;
    }
    return nullptr;
}

const char* WebFormat::core_setting_key(const std::string& web) {
    for (const auto& [c, w] : kSettingKeys) {
        if (web == w) return c;
    }
    return nullptr;
}

json WebFormat::settings(const json& values) {
    if (!values.is_object()) return nullptr;

    json out = json::object();
    for (const auto& [key, value] : values.items()) {
        const char* web = web_setting_key(key);
        if (!web) continue;
        out[web] = key == "auto_dim_min" ? dim_to_web(value) : value;
    }

    return out;
}

/* Thời gian tự giảm sáng màn hình
 * + Core lưu số phút dạng 0, 1, 5, 15
 * + web dùng chuỗi "off", "1m", "5m", "15m"
 */
json WebFormat::dim_to_web(const json& minutes) {
    if (!minutes.is_number_integer()) return nullptr;
    const int count = minutes.get<int>();
    return count <= 0 ? std::string("off") : std::to_string(count) + "m";
}

json WebFormat::dim_to_core(const json& web_value) {
    if (web_value == "off") return 0;
    if (web_value == "1m")  return 1;
    if (web_value == "5m")  return 5;
    if (web_value == "15m") return 15;
    return nullptr;
}

json WebFormat::mqtt(const json& section) {
    if (!section.is_object()) return nullptr;

    const json broker = section.value("broker", json());
    return {
        {"state",           section.value("state", json("disabled"))},
        {"host",            broker.is_object() ? broker.value("host", json()) : json()},
        {"port",            broker.is_object() ? broker.value("port", json()) : json()},
        {"last_publish_ts", section.value("last_publish_ts", json())},
        {"queued",          section.value("queued", json())}
    };
}

/**
 * installed là done, hai state lỗi gộp thành failed kèm failed_in, error chỉ giữ message.
 */
void WebFormat::apply_ota(json& ota, const json& section) {
    if (!section.is_object()) return;

    const json state = section.value("state", json("idle"));
    const json error = section.value("error", json());

    json web_state = state;
    json failed_in = nullptr;
    if (state == "installed") {
        web_state = "done";
    } else if (state == "download_failed") {
        web_state = "failed";
        failed_in = "download";
    } else if (state == "install_failed") {
        web_state = "failed";
        failed_in = "install";
    }

    ota["state"]     = web_state;
    ota["percent"]   = section.value("percent", json());
    ota["url"]       = section.value("url", json());
    ota["version"]   = section.value("version", json());
    ota["source"]    = section.value("source", json());
    ota["error"]     = error.is_string() ? error : json();
    ota["failed_in"] = failed_in;
}

// Các mã lỗi của daemon có nghĩa là "đang bận, thử lại sau".
bool WebFormat::busy_error(const std::string& code) {
    return code == "busy" ||
           code == "reboot_pending" ||
           code == "trial_boot" ||
           code == "already_rebooting" ||
           code == "nothing_installed";
}

void WebFormat::send_daemon_error(HttpResponse& response, const DaemonLink::Result& result) {
    if (result.error != WebError::rejected)   response.error(503, "daemon_unavailable");
    else if (busy_error(result.code))         response.error(409, "busy");
    else if (result.code == "invalid_params") response.error(400, "invalid_value");
    else                                      response.error(400, "bad_request");
}

void WebFormat::send_wifi_error(HttpResponse& response, WebError error) {
    switch (error) {
    case WebError::none:          return;
    case WebError::unavailable:   return response.error(503, "daemon_unavailable");
    case WebError::busy:          return response.error(409, "busy");
    case WebError::timeout:       return response.error(504, "timeout");
    case WebError::auth_failed:   return response.error(400, "auth_failed");
    case WebError::rejected:
    case WebError::invalid_value: return response.error(400, "invalid_value");
    }
}

} // namespace sensornode::web
