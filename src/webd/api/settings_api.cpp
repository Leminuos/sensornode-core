#include "webd/api/settings_api.h"

#include "common/core/log.h"
#include "webd/api/http_errors.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>

namespace sensornode::web {

using nlohmann::json;

namespace {

bool valid_interval_s(std::int64_t seconds) {
    return seconds == 5 || seconds == 10 || seconds == 30 || seconds == 60;
}

bool parse_broker(const std::string& body, std::string& host, int& port) {
    const json broker = json::parse(body, nullptr, false);
    if (!broker.is_object() || !broker.contains("host") || !broker["host"].is_string() || !broker.contains("port") ||
        !broker["port"].is_number_integer()) {
        return false;
    }
    host = broker["host"].get<std::string>();
    port = broker["port"].get<int>();
    const bool host_ok = !host.empty() && host.size() <= 64 &&
        std::all_of(host.begin(), host.end(),
                    [](unsigned char ch) { return std::isalnum(ch) || ch == '.' || ch == '-'; });
    return host_ok && port > 0 && port < 65536;
}

} // namespace

SettingsApi::SettingsApi(HttpServer& http, SettingsModel& settings, TelemetryModel& telemetry)
    : settings_(settings), telemetry_(telemetry) {
    http.route("PUT", "/api/settings", [this](const HttpRequest& req, HttpResponse response) {
        put_settings(req, std::move(response));
    });
    http.route("POST", "/api/settings/reset", [this](const HttpRequest&, HttpResponse response) {
        reset_settings(std::move(response));
    });
    http.route("PUT", "/api/mqtt", [this](const HttpRequest& req, HttpResponse response) {
        put_mqtt(req, std::move(response));
    });
}

/**
 * Chu kỳ đo gửi cho telemetryd trước: telemetryd nhận thì mới lưu sampling_period_s vào settingsd.
 */
void SettingsApi::put_settings(const HttpRequest& req, HttpResponse response) {
    const json body = json::parse(req.body, nullptr, false);
    if (!body.is_object() || body.empty()) return response.error(400, "bad_request");

    json values = json::object();  // key và giá trị theo settingsd
    std::int64_t interval_s = 0;
    for (const auto& [web, value] : body.items()) {
        if (web == "interval_s") {
            if (!value.is_number_integer() || !valid_interval_s(value.get<std::int64_t>())) {
                return response.error(400, "invalid_value");
            }
            interval_s = value.get<std::int64_t>();
            continue;
        }
        const char* core = SettingsModel::core_key(web);
        // Độ sáng chỉ đổi trên màn hình thiết bị.
        if (!core || web == "brightness") return response.error(400, "bad_request");
        json core_value = SettingsModel::core_value(web, value);
        if (core_value.is_null()) return response.error(400, "invalid_value");
        values[core] = std::move(core_value);
    }

    if (interval_s == 0) return save_settings(std::move(values), std::move(response));

    auto on_interval = [this, values, interval_s, response](const DaemonClient::Reply& reply) mutable {
        if (!reply.ok()) {
            SN_LOG_WARN("api", "set_interval failed: %s", reply.describe());
            return response.error(503, reply.status == DaemonClient::Status::unavailable ? "daemon_unavailable"
                                                                                            : "telemetry_timeout");
        }
        values["sampling_period_s"] = interval_s;
        save_settings(std::move(values), std::move(response));
    };
    telemetry_.set_interval(interval_s * 1000, std::move(on_interval));
}

void SettingsApi::save_settings(json values, HttpResponse response) {
    settings_.set_many(values, [this, response](const DaemonClient::Reply& reply) mutable {
        if (!reply.ok()) return send_daemon_error(response, reply);
        response.json(200, {{"settings", settings_.to_web()}});
    });
}

/**
 * settingsd chỉ lưu sampling_period_s, nên sau khi reset phải báo telemetryd đổi chu kỳ đo ngay.
 */
void SettingsApi::reset_settings(HttpResponse response) {
    settings_.reset([this, response](const DaemonClient::Reply& reply) mutable {
        if (!reply.ok()) {
            if (reply.status != DaemonClient::Status::rejected) return response.error(503, "daemon_unavailable");
            return response.error(500, "save_failed");
        }
        const json period = settings_.value("sampling_period_s");
        if (period.is_number_integer()) {
            telemetry_.set_interval(period.get<std::int64_t>() * 1000, [](const DaemonClient::Reply& interval_reply) {
                if (!interval_reply.ok()) {
                    SN_LOG_WARN("api", "set_interval after reset failed: %s", interval_reply.describe());
                }
            });
        }
        response.json(200, {{"settings", settings_.to_web()}});
    });
}

/**
 * settingsd phát event settings, telemetryd và otad tự chuyển sang broker mới.
 */
void SettingsApi::put_mqtt(const HttpRequest& req, HttpResponse response) {
    std::string host;
    int port = 0;
    if (!parse_broker(req.body, host, port)) return response.error(400, "invalid_value");

    settings_.set_many({{"mqtt_host", host}, {"mqtt_port", port}}, [response](const DaemonClient::Reply& reply) mutable {
        if (!reply.ok()) return send_daemon_error(response, reply);
        response.json(200, json::object());
    });
}

} // namespace sensornode::web
