#include "webd/model/ota_model.h"

#include "common/ipc/socket_paths.h"

namespace sensornode::web {

using nlohmann::json;

OtaModel::OtaModel() : client_("otad", kOtaSocket) {
    client_.on_ready([this]() { load_state(); });
    client_.on_event([this](const std::string& event, const json& data) { on_event(event, data); });
    client_.on_lost([this]() { on_reload_(); });
}

void OtaModel::check(ReplyHandler on_reply) {
    client_.get_state(std::move(on_reply), {"manifest", "mqtt"});
}

void OtaModel::install(const std::optional<std::string>& url, ReplyHandler on_reply) {
    json params = json::object();
    if (url) params["url"] = *url;
    client_.send_request("install", std::move(params), std::move(on_reply));
}

void OtaModel::install_file(const std::string& path, const std::string& version, ReplyHandler on_reply) {
    json params = {{"file", path}};
    if (!version.empty()) params["version"] = version;
    client_.send_request("install", std::move(params), std::move(on_reply));
}

void OtaModel::reboot(ReplyHandler on_reply) {
    client_.send_request("reboot", json::object(), std::move(on_reply));
}

void OtaModel::dismiss_rollback(ReplyHandler on_reply) {
    client_.send_request("dismiss_rollback", json::object(), std::move(on_reply));
}

void OtaModel::load_state() {
    client_.get_state([this](const DaemonClient::Reply& reply) {
        if (reply.ok()) {
            const json& state = reply.result;
            loaded_   = true;
            ota_      = state.value("ota", json());
            manifest_ = state.value("manifest", json());
            rollback_ = state.value("rollback", json());
            system_   = state.value("system", system_);
        }
        on_reload_();
    });
}

void OtaModel::refresh_system() {
    client_.get_state([this](const DaemonClient::Reply& reply) {
        if (reply.ok()) system_ = reply.result.value("system", system_);
        on_change_("ota", web_event());
    }, {"system"});
}

void OtaModel::on_event(const std::string& event, const json& data) {
    if (event == "ota") {
        const std::string before = ota_.is_object() ? web_state() : std::string();  // chưa có section là đổi
        loaded_ = true;
        if (data.is_object()) ota_ = data;
        // Cài xong hoặc bắt đầu reboot thì active_slot và ustate cũng đổi, phải đọc lại system rồi mới báo.
        if (web_state() != before) return refresh_system();
    }
    else if (event == "manifest") {
        loaded_   = true;
        manifest_ = data;
    }
    else if (event == "rollback") {
        loaded_   = true;
        rollback_ = data;
    }
    else if (event == "system") {
        if (data.is_object()) system_ = data;
    }
    else {
        return;
    }
    
    on_change_("ota", web_event());
}

std::string OtaModel::web_state() const {
    if (!loaded_) return {};
    const std::string state = ota_.is_object() ? ota_.value("state", "idle") : "idle";
    if (state == "installed") return "done";
    if (state == "download_failed" || state == "install_failed") return "failed";
    return state;
}

json OtaModel::web_ota() const {
    if (!loaded_) return nullptr;
    const json section = ota_.is_object() ? ota_ : json::object();
    const std::string state = section.value("state", "idle");
    const json error = section.value("error", json());

    json failed_in = nullptr;
    if (state == "download_failed") failed_in = "download";
    else if (state == "install_failed") failed_in = "install";

    return {
        {"state",     web_state()},
        {"percent",   section.value("percent", json())},
        {"url",       section.value("url", json())},
        {"error",     error.is_string() ? error : json()},  // chỉ giữ message
        {"failed_in", failed_in},
        {"version",   section.value("version", json())},
        {"available", manifest_},
        {"source",    section.value("source", json())},
    };
}

json OtaModel::web_rollback() const {
    const json version = rollback_.is_object() ? rollback_.value("version", json()) : json();
    if (!version.is_string()) return nullptr;
    return {{"version", version}};
}

json OtaModel::web_event() const {
    return {{"ota", web_ota()}, {"system", system_}, {"rollback", web_rollback()}};
}

} // namespace sensornode::web
