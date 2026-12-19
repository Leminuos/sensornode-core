#include "webd/model/telemetry_model.h"

#include "common/ipc/socket_paths.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kIntervalWait = 3s;  // telemetryd chỉ trả lời sau khi đã đổi chu kỳ đo

struct Sensor {
    const char* id;
    const char* column;
};

constexpr Sensor kSensors[] = {
    {"sht30",  "temp_c"},
    {"bh1750", "lux"},
};

} // namespace

TelemetryModel::TelemetryModel(History& history) : client_("telemetryd", kTelemetrySocket), history_(history) {
    client_.on_ready([this]() { load_state(); });
    client_.on_event([this](const std::string& event, const json& data) { on_event(event, data); });
    client_.on_lost([this]() { on_reload_(); });
}

void TelemetryModel::set_interval(std::int64_t interval_ms, ReplyHandler on_reply) {
    const auto on_done = [this, interval_ms, on_reply](const DaemonClient::Reply& reply) {
        if (reply.ok()) interval_ms_ = interval_ms;
        on_reply(reply);
    };
    client_.send_request("set_interval", {{"interval_ms", interval_ms}}, on_done, kIntervalWait);
}

void TelemetryModel::load_state() {
    client_.get_state([this](const DaemonClient::Reply& reply) {
        if (reply.ok()) {
            const json& state = reply.result;
            const json node = state.value("node", json());
            if (node.is_object()) node_ = node;

            const json sampling = state.value("sampling", json());
            if (sampling.is_object()) interval_ms_ = sampling.value("interval_ms", std::int64_t{0});

            mqtt_   = state.value("mqtt", json());
            latest_ = state.value("sample", json());
            if (latest_.is_object()) update_last_ok(latest_);
            update_sensors(state.value("sensors", json()));
        }
        on_reload_();
    });
}

void TelemetryModel::on_event(const std::string& event, const json& data) {
    if (event == "sample") {
        latest_ = data;
        if (latest_.is_object()) update_last_ok(latest_);
        on_change_("sample", latest_);
    }
    else if (event == "sensors") {
        if (update_sensors(data)) on_change_("telemetry", web_telemetry());
    }
    else if (event == "sampling") {
        if (data.is_object()) interval_ms_ = data.value("interval_ms", interval_ms_);
        on_change_("telemetry", web_telemetry());
    }
    else if (event == "mqtt") {
        mqtt_ = data;
        on_change_("mqtt", web_mqtt());
    }
}

json TelemetryModel::node_id() const {
    return node_.is_object() ? node_.value("id", json()) : json();
}

json TelemetryModel::mac() const {
    return node_.is_object() ? node_.value("mac", json()) : json();
}

json TelemetryModel::web_telemetry() const {
    return {
        {"interval_ms", interval_ms_ > 0 ? json(interval_ms_) : json()},
        {"sensors",     web_sensors()},
    };
}

json TelemetryModel::web_mqtt() const {
    if (!mqtt_.is_object()) return nullptr;
    const json broker = mqtt_.value("broker", json());
    return {
        {"state",           mqtt_.value("state", json("disabled"))},
        {"host",            broker.is_object() ? broker.value("host", json()) : json()},
        {"port",            broker.is_object() ? broker.value("port", json()) : json()},
        {"last_publish_ts", mqtt_.value("last_publish_ts", json())},
        {"queued",          mqtt_.value("queued", json())},
    };
}

json TelemetryModel::web_sensors() const {
    json out = json::object();
    for (const Sensor& sensor : kSensors) {
        const json status = sensors_.value(sensor.id, json());
        const auto last_ok = last_ok_ts_.find(sensor.id);
        out[sensor.id] = {
            {"ok",         status.is_object() && status.value("state", json()) == "active"},
            {"error",      status.is_object() ? status.value("error", json()) : json()},
            {"last_ok_ts", last_ok != last_ok_ts_.end() ? json(last_ok->second) : json()},
        };
    }
    return out;
}

bool TelemetryModel::update_sensors(const json& section) {
    if (!section.is_object()) return false;
    const json before = web_sensors();
    for (const Sensor& sensor : kSensors) {
        const json status = section.value(sensor.id, json());
        if (status.is_object()) sensors_[sensor.id] = status;
    }
    return web_sensors() != before;
}

void TelemetryModel::update_last_ok(const json& sample) {
    const std::int64_t ts = sample.value("ts", std::int64_t{0});
    for (const Sensor& sensor : kSensors) {
        const json value = sample.value(sensor.column, json());
        if (!value.is_null()) {
            last_ok_ts_[sensor.id] = ts;
        }
        else if (last_ok_ts_.count(sensor.id) == 0) {
            const std::int64_t last = history_.last_ok(sensor.column);
            if (last > 0) last_ok_ts_[sensor.id] = last;
        }
    }
}

} // namespace sensornode::web
