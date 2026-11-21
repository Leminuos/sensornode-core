#include "telemetryd/protocol.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstring>

namespace sensornode {

using nlohmann::json;

namespace {

json reading(double value, bool valid) {
    if (!valid) return nullptr;
    return std::round(value * 100.0) / 100.0;
}

json sample_to_json(const Sample& sample) {
    json errors = json::array();
    for (const auto& e : sample.errors) {
        errors.push_back({{"sensor", e.sensor}, {"error", std::strerror(-e.err)}});
    }

    return {
        {"ts",      sample.ts_ms},
        {"temp_c",  reading(sample.temp_c,  !sample.failed(kSht30))},
        {"humi_rh", reading(sample.humi_rh, !sample.failed(kSht30))},
        {"lux",     reading(sample.lux,     !sample.failed(kBh1750))},
        {"errors",  std::move(errors)},
    };
}

// Chuyển json thành một dòng gửi qua socket.
std::string to_line(const json& message) {
    return message.dump(-1, ' ', false, json::error_handler_t::replace);
}

json broker_json(const MqttStatus& mqtt) {
    if (mqtt.host.empty()) return nullptr;
    return {{"host", mqtt.host}, {"port", mqtt.port}};
}

json error_reply(json reply, const char* msg) {
    reply["ok"]    = false;
    reply["error"] = msg;
    return reply;
}

json error_reply(json reply, telemetry::TelemetryError err) {
    return error_reply(std::move(reply), error_name(err));
}

} // namespace

std::string make_hello(std::chrono::milliseconds interval, const std::string& node,
                       const std::string& mac, const MqttStatus& mqtt) {
    return to_line({
        {"type",            "hello"},
        {"daemon",          "telemetryd"},
        {"version",         SENSORNODE_VERSION},
        {"interval_ms",     interval.count()},
        {"node",            node},
        {"mac",             mac.empty() ? json(nullptr) : json(mac)},
        {"mqtt",            mqtt.state},
        {"broker",          broker_json(mqtt)},
        {"queued",          mqtt.queued < 0 ? json(nullptr) : json(mqtt.queued)},
        {"last_publish_ts", mqtt.last_publish_ms > 0 ? json(mqtt.last_publish_ms) : json(nullptr)},
    });
}

std::string make_mqtt_test_reply(json reply, const char* detail, telemetry::TelemetryError err) {
    if (err == telemetry::TelemetryError::mqtt_failed && detail) return to_line(error_reply(std::move(reply), detail));
    if (err != telemetry::TelemetryError::none) return to_line(error_reply(std::move(reply), err));
    reply["ok"] = true;
    return to_line(reply);
}

std::string make_mqtt_event(const MqttStatus& mqtt) {
    return to_line({
        {"type",            "mqtt"},
        {"state",           mqtt.state},
        {"broker",          broker_json(mqtt)},
        {"queued",          mqtt.queued < 0 ? json(nullptr) : json(mqtt.queued)},
        {"last_publish_ts", mqtt.last_publish_ms > 0 ? json(mqtt.last_publish_ms) : json(nullptr)},
    });
}

std::string make_interval_event(std::chrono::milliseconds interval) {
    return to_line({{"type", "interval"}, {"interval_ms", interval.count()}});
}

std::string make_sample_event(const Sample& sample) {
    json j = sample_to_json(sample);
    j["type"] = "sample";
    return to_line(j);
}

std::string make_sample_payload(const Sample& sample) {
    return to_line(sample_to_json(sample));
}

std::string handle_command(const std::string& line, const Sample* latest, const IntervalSetter& set_interval,
                           std::optional<MqttTestRequest>& test) {
    test.reset();
    json reply = {{"type", "reply"}};

    const json req = json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return to_line(error_reply(std::move(reply), telemetry::TelemetryError::invalid_json));
    }

    const auto id = req.find("id");
    if (id != req.end()) reply["id"] = *id;

    const auto cmd_it = req.find("cmd");
    if (cmd_it == req.end() || !cmd_it->is_string()) {
        return to_line(error_reply(std::move(reply), telemetry::TelemetryError::missing_cmd));
    }

    const std::string& cmd = cmd_it->get_ref<const std::string&>();
    reply["cmd"] = cmd;

    if (cmd == "ping") {
        reply["ok"] = true;
    } else if (cmd == "get_latest") {
        if (!latest) return to_line(error_reply(std::move(reply), telemetry::TelemetryError::no_sample_yet));
        reply["ok"]     = true;
        reply["sample"] = sample_to_json(*latest);
    } else if (cmd == "set_interval") {
        const auto value = req.find("interval_ms");
        if (value == req.end() || !value->is_number_integer()) {
            return to_line(error_reply(std::move(reply), telemetry::TelemetryError::invalid_interval));
        }
        const auto ms = value->get<long long>();
        if (ms < kMinInterval.count() || ms > kMaxInterval.count()) {
            return to_line(error_reply(std::move(reply), telemetry::TelemetryError::invalid_interval));
        }
        set_interval(std::chrono::milliseconds{ms});
        reply["ok"] = true;
    } else if (cmd == "mqtt_test") {
        const auto host = req.find("host");
        const auto port = req.find("port");
        if (host == req.end() || !host->is_string() || host->get_ref<const std::string&>().empty() ||
            host->get_ref<const std::string&>().size() > 255 ||
            port == req.end() || !port->is_number_integer() || port->get<long long>() < 1 ||
            port->get<long long>() > 65535) {
            return to_line(error_reply(std::move(reply), telemetry::TelemetryError::invalid_broker));
        }
        test = MqttTestRequest{std::move(reply), host->get<std::string>(), port->get<int>()};
        return {};
    } else {
        return to_line(error_reply(std::move(reply), telemetry::TelemetryError::unknown_command));
    }

    return to_line(reply);
}

} // namespace sensornode
