#include "webd/settings_control.h"

#include "common/core/log.h"
#include "webd/web_format.h"

#include <algorithm>
#include <cctype>
#include <chrono>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kIntervalWait = 3s;     // chờ telemetryd đổi chu kỳ

bool valid_interval(std::int64_t interval_s) {
    return interval_s == 5 || interval_s == 10 || interval_s == 30 || interval_s == 60;
}

bool parse_broker(const std::string& body, std::string& host, int& port) {
    const json broker = json::parse(body, nullptr, false);
    if (!broker.is_object() ||
        !broker.contains("host") || !broker["host"].is_string() ||
        !broker.contains("port") || !broker["port"].is_number_integer()) {
        return false;
    }

    host = broker["host"].get<std::string>();
    port = broker["port"].get<int>();

    const bool host_ok = !host.empty() && host.size() <= 64 &&
        std::all_of(host.begin(), host.end(), [](unsigned char ch) {
            return std::isalnum(ch) || ch == '.' || ch == '-';
        });

    return host_ok && port > 0 && port < 65536;
}

} // namespace

SettingsControl::SettingsControl(Daemons& daemons, WebState& state)
    : daemons_(daemons), state_(state) {}

/**
 * Body là các key theo tên web. interval_s đổi chu kỳ đo, phải gửi cho telemetryd trước:
 * telemetryd nhận thì mới lưu vào settingsd.
 */
void SettingsControl::update(const HttpRequest& req, HttpResponse response) {
    const json body = json::parse(req.body, nullptr, false);
    if (!body.is_object() || body.empty()) return response.error(400, "bad_request");

    auto job = std::make_shared<UpdateJob>(UpdateJob{{}, 0, std::move(response)});
    std::int64_t interval_s = 0;

    for (const auto& [web, value] : body.items()) {
        if (web == "interval_s") {
            if (!value.is_number_integer()) return job->response.error(400, "invalid_value");
            interval_s = value.get<std::int64_t>();
            if (!valid_interval(interval_s)) return job->response.error(400, "invalid_value");
            continue;
        }

        const char* core = WebFormat::core_setting_key(web);
        // Độ sáng chỉ đổi trên màn hình thiết bị.
        if (!core || web == "brightness") return job->response.error(400, "bad_request");

        json core_value = web == "dim" ? WebFormat::dim_to_core(value) : value;
        if (core_value.is_null()) return job->response.error(400, "invalid_value");

        job->values.emplace_back(core, std::move(core_value));
    }

    if (interval_s == 0) return apply_next(job);
    set_interval(job, interval_s);
}

void SettingsControl::set_interval(std::shared_ptr<UpdateJob> job, std::int64_t interval_s) {
    const json params = {{"interval_ms", interval_s * 1000}};

    daemons_.telemetry.call("set_interval", params, [this, job, interval_s](const DaemonLink::Result& result) {
        if (!result.ok()) {
            SN_LOG_WARN("api", "set_interval failed: %s", result.describe());
            const char* code = result.error == WebError::unavailable ? "daemon_unavailable" : "telemetry_timeout";
            return job->response.error(503, code);
        }

        state_.set_interval_ms(interval_s * 1000);
        job->values.insert(job->values.begin(), {"sampling_period_s", interval_s});
        apply_next(job);
    }, kIntervalWait);
}

void SettingsControl::apply_next(std::shared_ptr<UpdateJob> job) {
    if (job->next == job->values.size()) {
        return job->response.json(200, {{"settings", state_.web_settings()}});
    }

    const auto& [key, value] = job->values[job->next];
    const json params = {
        {"key", key},
        {"value", value},
        {"source", "web"}
    };

    daemons_.settings.call("set", params, [this, job, key = key, value = value](const DaemonLink::Result& result) {
        if (!result.ok()) return WebFormat::send_daemon_error(job->response, result);

        state_.set_core_setting(key, value);
        ++job->next;
        apply_next(job);
    });
}

// Đưa settings về mặc định, rồi báo telemetryd áp dụng chu kỳ đo mặc định ngay.
void SettingsControl::reset(HttpResponse response) {
    daemons_.settings.call("reset", {{"source", "web"}}, [this, response](const DaemonLink::Result& result) mutable {
        if (!result.ok()) {
            if (result.error != WebError::rejected) return response.error(503, "daemon_unavailable");
            return response.error(500, "save_failed");
        }

        state_.set_core_settings(result.result.value("values", state_.core_settings()));

        // settingsd chỉ lưu sampling_period_s, telemetryd cần được báo để đổi chu kỳ ngay.
        const json period = state_.core_settings().value("sampling_period_s", json());
        if (period.is_number_integer()) {
            const json params = {{"interval_ms", period.get<std::int64_t>() * 1000}};
            daemons_.telemetry.call("set_interval", params, [](const DaemonLink::Result& interval_result) {
                if (!interval_result.ok()) {
                    SN_LOG_WARN("api", "set_interval after reset failed: %s", interval_result.describe());
                }
            });
        }

        response.json(200, {{"settings", state_.web_settings()}});
    });
}

// settingsd phát event settings, telemetryd và otad tự chuyển sang broker mới.
void SettingsControl::set_broker(const HttpRequest& req, HttpResponse response) {
    std::string host;
    int port = 0;
    if (!parse_broker(req.body, host, port)) return response.error(400, "invalid_value");

    const json host_params = {
        {"key", "mqtt_host"},
        {"value", host},
        {"source", "web"}
    };
    const json port_params = {
        {"key", "mqtt_port"},
        {"value", port},
        {"source", "web"}
    };

    daemons_.settings.call("set", host_params, [this, response, port_params](const DaemonLink::Result& result) mutable {
        if (!result.ok()) return WebFormat::send_daemon_error(response, result);

        daemons_.settings.call("set", port_params, [response](const DaemonLink::Result& port_result) mutable {
            if (!port_result.ok()) return WebFormat::send_daemon_error(response, port_result);
            response.json(200, json::object());
        });
    });
}

} // namespace sensornode::web
