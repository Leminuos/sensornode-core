#include "webd/api/data_api.h"

#include "webd/sysinfo.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

constexpr std::int64_t kHistoryTtlMs = 15000;

} // namespace

DataApi::DataApi(HttpServer& http, History& history, SnapshotReader snapshot)
    : history_(history), snapshot_(std::move(snapshot)) {
    http.route("GET", "/api/state", [this](const HttpRequest&, HttpResponse response) {
        response.json(200, snapshot_());
    });

    http.route("GET", "/api/history", [this](const HttpRequest& req, HttpResponse response) {
        get_history(req, std::move(response));
    });
    
    http.route("GET", "/api/export", [this](const HttpRequest& req, HttpResponse response) {
        get_export(req, std::move(response));
    });
}

void DataApi::get_history(const HttpRequest& req, HttpResponse response) {
    const std::string range = req.query_value("range", "24h");
    if (!History::valid_range(range)) return response.error(400, "invalid_value");

    const std::int64_t now = wall_ms();
    auto& [read_at, rows] = history_cache_[range];
    if (rows.is_null() || now - read_at > kHistoryTtlMs) {
        json fresh = history_.range(range, now);
        if (fresh.is_null()) return response.error(503, "daemon_unavailable");
        read_at = now;
        rows    = std::move(fresh);
    }
    response.json(200, rows);
}

void DataApi::get_export(const HttpRequest& req, HttpResponse response) {
    const std::string range = req.query_value("range", "24h");
    if (!History::valid_export(range)) return response.error(400, "invalid_value");
    std::string body = history_.export_rows(range, wall_ms());
    if (body.empty()) return response.error(503, "daemon_unavailable");
    response.send(200, std::move(body), "application/json");
}

} // namespace sensornode::web
