#include "webd/api/system_api.h"

#include "common/core/log.h"
#include "webd/api/http_errors.h"
#include "webd/sysinfo.h"

namespace sensornode::web {

using nlohmann::json;

SystemApi::SystemApi(HttpServer& http, PowerModel& power, const OtaModel& ota, const json& device)
    : power_(power), ota_(ota), device_(device) {
    http.route("GET", "/api/system", [this](const HttpRequest&, HttpResponse response) {
        get_system(std::move(response));
    });
    http.route("POST", "/api/system/restart", [this](const HttpRequest&, HttpResponse response) {
        restart(std::move(response));
    });
    http.route("GET", "/api/logs", [this](const HttpRequest& req, HttpResponse response) {
        get_logs(req, std::move(response));
    });
}

void SystemApi::get_system(HttpResponse response) {
    json resources = SystemInfo::read_resources();
    resources["uptime_s"] = (wall_ms() - SystemInfo::boot_time_ms()) / 1000;
    resources["kernel"]   = device_.value("kernel", json());
    response.json(200, resources);
}

/**
 * Không cho reboot khi đang tải hoặc đang ghi firmware.
 */
void SystemApi::restart(HttpResponse response) {
    const std::string ota_state = ota_.web_state();
    if (ota_state == "downloading" || ota_state == "installing") return response.error(409, "busy");

    SN_LOG_NOTICE("api", "restart requested from web");
    power_.reboot([response](const DaemonClient::Reply& reply) mutable {
        if (reply.ok()) response.json(200, json::object());
        else send_daemon_error(response, reply, {{"reboot_failed", 500, "reboot_failed"}});
    });
}

void SystemApi::get_logs(const HttpRequest& req, HttpResponse response) {
    if (device_.value("build", "") != "dev") return response.error(404, "not_found");

    const std::string source = req.query_value("source", "all");
    if (!Journal::valid_source(source)) return response.error(400, "invalid_value");

    journal_.read(source, [response](bool ok, json entries) mutable {
        if (!ok) return response.error(503, "daemon_unavailable");
        response.json(200, {{"entries", std::move(entries)}});
    });
}

} // namespace sensornode::web
