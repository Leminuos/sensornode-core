#include "webd/web_state.h"

#include "common/core/log.h"
#include "webd/sysinfo.h"
#include "webd/web_format.h"

#include <chrono>
#include <utility>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kPollPeriod = 5s;
constexpr auto kPingPeriod = 5s;

} // namespace

WebState::WebState(HttpServer& http, History& history, Wifi& wifi, Daemons& daemons, const std::string& build)
    : http_(http),
      history_(history),
      wifi_(wifi),
      daemons_(daemons),
      poll_timer_([this](std::uint64_t) { poll_system(); }),
      ping_timer_([this](std::uint64_t) { emit("ping", {{"ts", wall_ms()}}); }) {
    device_ = SystemInfo::read_device();
    device_["build"]   = build;
    device_["node"]    = nullptr;
    device_["mac"]     = nullptr;
    device_["boot_ts"] = SystemInfo::boot_time_ms();

    const json no_sensor = {
        {"ok", false},
        {"last_ok_ts", nullptr},
        {"error", nullptr}
    };
    sensors_ = {
        {"sht30", no_sensor},
        {"bh1750", no_sensor}
    };

    network_ = SystemInfo::read_network();
    time_    = SystemInfo::read_time();

    daemons_.telemetry.on_event([this](const std::string& event, const json& data) { on_telemetry(event, data); });
    daemons_.settings.on_event([this](const std::string& event, const json& data) { on_settings(event, data); });
    daemons_.ota.on_event([this](const std::string& event, const json& data) { on_ota(event, data); });

    for (DaemonLink* link : daemons_.all()) {
        link->on_down([this, link]() {
            SN_LOG_WARN("ipc", "%s went away", link->name().c_str());
            emit_state();
        });
    }
}

void WebState::start() {
    poll_timer_.start_periodic(kPollPeriod);
    ping_timer_.start_periodic(kPingPeriod);
}

/* ---------------------------------------------------------------------------------------------
 * Trạng thái theo định dạng web
 * ------------------------------------------------------------------------------------------- */

json WebState::snapshot() const {
    return {
        {"now",       wall_ms()},
        {"device",    device_},
        {"telemetry", web_telemetry()},
        {"latest",    latest_},
        {"mqtt",      mqtt_},
        {"settings",  web_settings()},
        {"ota",       web_ota()},
        {"system",    system_},
        {"rollback",  web_rollback()},
        {"network",   network_},
        {"time",      time_},
    };
}

json WebState::web_settings() const {
    return WebFormat::settings(settings_);
}

std::string WebState::ota_state() const {
    return ota_.is_object() ? ota_.value("state", "") : std::string();
}

void WebState::set_core_setting(const std::string& key, const json& value) {
    if (settings_.is_object()) settings_[key] = value;
}

json WebState::web_telemetry() const {
    return {
        {"interval_ms", interval_ms_ > 0 ? json(interval_ms_) : json(nullptr)},
        {"sensors", sensors_}
    };
}

json WebState::web_ota() const {
    if (!ota_.is_object()) return nullptr;

    return {
        {"state",     ota_.value("state", "idle")},
        {"percent",   ota_.value("percent", json())},
        {"url",       ota_.value("url", json())},
        {"error",     ota_.value("error", json())},
        {"failed_in", ota_.value("failed_in", json())},
        {"version",   ota_.value("version", json())},
        {"available", ota_.value("available", json())},
        {"source",    ota_.value("source", json())},
    };
}

json WebState::web_rollback() const {
    if (!ota_.is_object()) return nullptr;

    const json& version = ota_.contains("rolled_back") ? ota_["rolled_back"] : json();
    if (!version.is_string()) return nullptr;

    return {{"version", version}};
}

json WebState::ota_event() const {
    return {
        {"ota", web_ota()},
        {"system", system_},
        {"rollback", web_rollback()}
    };
}

/* ---------------------------------------------------------------------------------------------
 * SSE
 * ------------------------------------------------------------------------------------------- */

void WebState::emit(const char* event, const json& data) {
    if (http_.sse_count() == 0) return;   // không ai nghe thì không cần dump JSON
    http_.sse_broadcast(event, data.dump(-1, ' ', false, json::error_handler_t::replace));
}

void WebState::emit_state() {
    emit("state", snapshot());
}

/* ---------------------------------------------------------------------------------------------
 * telemetryd
 * ------------------------------------------------------------------------------------------- */

void WebState::on_telemetry(const std::string& event, const json& data) {
    if (event == "hello") {
        load_telemetry();
    } else if (event == "sample") {
        latest_ = data;
        update_last_ok(latest_);
        emit("sample", latest_);
    } else if (event == "sensors") {
        if (update_sensors(data)) emit("telemetry", web_telemetry());
    } else if (event == "sampling") {
        if (data.is_object()) interval_ms_ = data.value("interval_ms", interval_ms_);
        emit("telemetry", web_telemetry());
    } else if (event == "mqtt") {
        mqtt_ = WebFormat::mqtt(data);
        emit("mqtt", mqtt_);
    }
}

void WebState::load_telemetry() {
    daemons_.telemetry.call("get_state", json::object(), [this](const DaemonLink::Result& result) {
        if (result.ok()) {
            const json& state = result.result;

            const json node = state.value("node", json());
            if (node.is_object()) {
                device_["node"] = node.value("id", json());
                device_["mac"]  = node.value("mac", json());
            }

            const json sampling = state.value("sampling", json());
            if (sampling.is_object()) interval_ms_ = sampling.value("interval_ms", std::int64_t{0});

            mqtt_   = WebFormat::mqtt(state.value("mqtt", json()));
            latest_ = state.value("sample", json());
            if (latest_.is_object()) update_last_ok(latest_);
            update_sensors(state.value("sensors", json()));
        }

        emit_state();
    });
}

// Trả về true khi trạng thái một cảm biến đổi.
bool WebState::update_sensors(const json& section) {
    if (!section.is_object()) return false;

    bool changed = false;
    for (const char* id : {"sht30", "bh1750"}) {
        const json status = section.value(id, json());
        if (!status.is_object()) continue;

        const bool ok    = status.value("state", json()) == "active";
        const json error = status.value("error", json());

        json& sensor = sensors_[id];
        if (sensor["ok"] != ok || sensor["error"] != error) changed = true;
        sensor["ok"]    = ok;
        sensor["error"] = error;
    }

    return changed;
}

// Mỗi cảm biến được đại diện bởi một cột trong sample; cột khác null thì cảm biến đọc được lúc đó.
void WebState::update_last_ok(const json& sample) {
    static const std::pair<const char*, const char*> kSensors[] = {
        {"sht30", "temp_c"},
        {"bh1750", "lux"}
    };

    const std::int64_t ts = sample.value("ts", std::int64_t{0});
    for (const auto& [id, column] : kSensors) {
        json& sensor = sensors_[id];
        if (sample.contains(column) && !sample[column].is_null()) {
            sensor["last_ok_ts"] = ts;
        } else if (sensor["last_ok_ts"].is_null()) {
            const std::int64_t last = history_.last_ok(column);
            if (last > 0) sensor["last_ok_ts"] = last;
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * settingsd
 * ------------------------------------------------------------------------------------------- */

void WebState::on_settings(const std::string& event, const json& data) {
    if (event == "hello") return load_settings();
    if (event != "settings" || !data.is_object()) return;

    const json values = data.value("values", json());
    if (!values.is_object()) return;

    // Event không liệt kê key vừa đổi nên tự so với bản đang giữ.
    json changed = json::array();
    for (const auto& [key, value] : values.items()) {
        const char* web = WebFormat::web_setting_key(key);
        if (web && (!settings_.is_object() || settings_.value(key, json()) != value)) changed.push_back(web);
    }
    settings_ = values;

    if (!changed.empty()) {
        emit("settings", {
            {"settings", web_settings()},
            {"changed", changed},
            {"source", data.value("source", json())}
        });
    }
}

void WebState::load_settings() {
    daemons_.settings.call("get_state", {{"sections", {"settings"}}}, [this](const DaemonLink::Result& result) {
        const json section = result.ok() ? result.result.value("settings", json()) : json();
        if (section.is_object()) settings_ = section.value("values", json());
        emit_state();
    });
}

/* ---------------------------------------------------------------------------------------------
 * otad
 * ------------------------------------------------------------------------------------------- */

void WebState::on_ota(const std::string& event, const json& data) {
    if (event == "hello") return load_ota();

    if (event == "system") {
        if (data.is_object()) system_ = data;
        return emit("ota", ota_event());
    }

    if (!ota_.is_object()) ota_ = json::object();

    if (event == "ota") {
        const json before = ota_.value("state", json());
        WebFormat::apply_ota(ota_, data);
        // active_slot và ustate đổi khi cài xong hoặc bắt đầu reboot, nên hỏi lại system.
        if (ota_.value("state", json()) != before) refresh_system();
        else emit("ota", ota_event());
    } else if (event == "manifest") {
        ota_["available"] = data;
        emit("ota", ota_event());
    } else if (event == "rollback") {
        ota_["rolled_back"] = data.is_object() ? data.value("version", json()) : json();
        emit("ota", ota_event());
    }
}

void WebState::load_ota() {
    daemons_.ota.call("get_state", json::object(), [this](const DaemonLink::Result& result) {
        if (result.ok()) {
            const json& state    = result.result;
            const json  rollback = state.value("rollback", json());

            ota_ = json::object();
            WebFormat::apply_ota(ota_, state.value("ota", json()));
            ota_["available"]   = state.value("manifest", json());
            ota_["rolled_back"] = rollback.is_object() ? rollback.value("version", json()) : json();
            system_ = state.value("system", system_);
        }

        emit_state();
    });
}

void WebState::refresh_system() {
    daemons_.ota.call("get_state", {{"sections", {"system"}}}, [this](const DaemonLink::Result& result) {
        if (result.ok()) system_ = result.result.value("system", system_);
        emit("ota", ota_event());
    });
}

/* ---------------------------------------------------------------------------------------------
 * Mạng và giờ
 * ------------------------------------------------------------------------------------------- */

void WebState::poll_system() {
    json network = SystemInfo::read_network();

    // Tên mạng, tín hiệu, bảo mật chỉ wpa_supplicant biết.
    if (network["wifi"].is_object() && wifi_.available()) {
        wifi_.status([this, network](const json& status) mutable {
            if (status.is_object()) {
                json& wifi = network["wifi"];
                wifi["connected"] = status["connected"].get<bool>() && wifi["connected"].get<bool>();
                for (const char* key : {"ssid", "signal_dbm", "security"}) wifi[key] = status[key];
            }
            publish_network(std::move(network));
        });
    } else {
        publish_network(std::move(network));
    }

    json now_time = SystemInfo::read_time();
    if (now_time != time_) {
        time_ = std::move(now_time);
        emit("time", time_);
    }
}

void WebState::publish_network(json network) {
    if (network == network_) return;
    network_ = std::move(network);
    emit("network", network_);
}

} // namespace sensornode::web
