#include "webd/application.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "webd/sysinfo.h"
#include "webd/web_format.h"

#include <sys/epoll.h>

#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>

namespace sensornode::web {

using nlohmann::json;

namespace {

constexpr std::size_t kMaxLogEntries = 100;     // số dòng log tối đa trả về

} // namespace

Application::Application(const Config& cfg)
    : build_(cfg.build)
    , signals_{SIGTERM, SIGINT, SIGHUP}
    , history_(cfg.db_path)
    , state_(http_, history_, wifi_, daemons_, cfg.build)
    , settings_control_(daemons_, state_)
    , ota_control_(daemons_, state_, cfg.upload_dir)
    , watchdog_([] { return true; })
{
    register_routes();
    http_.listen(cfg.bind, cfg.port);
    SN_LOG_INFO("http", "listening addr=%s port=%d", cfg.bind.c_str(), cfg.port);

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    daemons_.start();
    if (state_.has_wifi()) wifi_.start();
    state_.start();
}

Application::~Application()
{
    EventLoop::instance().remove(signals_.getfd());
}

void Application::run()
{
    SN_LOG_NOTICE("main", "ready");
    systemd::notify("READY=1");
    EventLoop::instance().run();
}

void Application::on_signal(int signo)
{
    switch (signo) {
    case SIGTERM:
    case SIGINT:
        SN_LOG_NOTICE("main", "shutting down signal=SIG%s", sigabbrev_np(signo));
        systemd::notify("STOPPING=1");
        EventLoop::instance().stop();
        break;
    case SIGHUP:
        SN_LOG_NOTICE("main", "reload not supported, ignored signal=SIGHUP");
        break;
    default:
        SN_LOG_WARN("main", "unexpected signal signo=%d", signo);
        break;
    }
}

void Application::register_routes()
{
    // Trạng thái
    http_.sse("/api/events", [this](HttpServer::SseId id) {
        http_.sse_send(id, "state", state_.snapshot().dump(-1, ' ', false, json::error_handler_t::replace));
    });

    http_.route("GET", "/api/state", [this](const HttpRequest&, HttpResponse response) {
        response.json(200, state_.snapshot());
    });

    http_.route("GET", "/api/system", [this](const HttpRequest&, HttpResponse response) {
        json resources = SystemInfo::read_resources();
        resources["uptime_s"] = (wall_ms() - SystemInfo::boot_time_ms()) / 1000;
        resources["kernel"]   = state_.kernel();
        response.json(200, resources);
    });

    // Dữ liệu đo và log
    http_.route("GET", "/api/history", [this](const HttpRequest& req, HttpResponse response) {
        const std::string range = req.query_value("range", "24h");
        if (!History::valid_range(range)) return response.error(400, "invalid_value");

        const json rows = history_.range(range, wall_ms());
        if (rows.is_null()) return response.error(503, "daemon_unavailable");
        response.json(200, rows);
    });

    http_.route("GET", "/api/export", [this](const HttpRequest& req, HttpResponse response) {
        const std::string range = req.query_value("range", "24h");
        if (!History::valid_export(range)) return response.error(400, "invalid_value");

        std::string body = history_.export_rows(range, wall_ms());
        if (body.empty()) return response.error(503, "daemon_unavailable");
        response.send(200, std::move(body), "application/json");
    });

    http_.route("GET", "/api/logs", [this](const HttpRequest& req, HttpResponse response) {
        if (build_ != "dev") return response.error(404, "not_found");

        const std::string source = req.query_value("source", "all");
        if (!valid_log_source(source)) return response.error(400, "invalid_value");
        read_logs(source, std::move(response));
    });

    // Settings
    http_.route("PUT", "/api/settings", [this](const HttpRequest& req, HttpResponse response) {
        settings_control_.update(req, std::move(response));
    });

    http_.route("POST", "/api/settings/reset", [this](const HttpRequest&, HttpResponse response) {
        settings_control_.reset(std::move(response));
    });

    http_.route("PUT", "/api/mqtt", [this](const HttpRequest& req, HttpResponse response) {
        settings_control_.set_broker(req, std::move(response));
    });

    // OTA và khởi động lại
    http_.route("POST", "/api/ota/check", [this](const HttpRequest&, HttpResponse response) {
        ota_control_.check(std::move(response));
    });

    http_.route("POST", "/api/ota/install", [this](const HttpRequest& req, HttpResponse response) {
        ota_control_.install(req, std::move(response));
    });

    http_.route("POST", "/api/ota/reboot", [this](const HttpRequest&, HttpResponse response) {
        ota_control_.reboot(std::move(response));
    });

    http_.route("POST", "/api/ota/rollback/dismiss", [this](const HttpRequest&, HttpResponse response) {
        ota_control_.dismiss_rollback(std::move(response));
    });

    http_.upload("/api/ota/upload", [this](const HttpRequest& req, HttpResponse& response) {
        return ota_control_.open_upload(req, response);
    });

    http_.route("POST", "/api/system/restart", [this](const HttpRequest&, HttpResponse response) {
        ota_control_.restart_device(std::move(response));
    });

    // Wi-Fi
    http_.route("POST", "/api/wifi/scan", [this](const HttpRequest&, HttpResponse response) {
        if (!state_.has_wifi()) return response.error(404, "not_found");

        wifi_.scan([this, response](const json& result, WebError error) {
            send_wifi_result(response, result, error);
        });
    });

    http_.route("POST", "/api/wifi/connect", [this](const HttpRequest& req, HttpResponse response) {
        if (!state_.has_wifi()) return response.error(404, "not_found");

        const json body = json::parse(req.body, nullptr, false);
        const bool valid = body.is_object() &&
                           body.contains("ssid") && body["ssid"].is_string() &&
                           (!body.contains("psk") || body["psk"].is_string()) &&
                           (!body.contains("hidden") || body["hidden"].is_boolean());
        if (!valid) return response.error(400, "bad_request");

        const std::string ssid   = body["ssid"].get<std::string>();
        const std::string psk    = body.value("psk", "");
        const bool        hidden = body.value("hidden", false);
        wifi_.connect(ssid, psk, hidden, [this, response](const json& result, WebError error) {
            send_wifi_result(response, result, error);
        });
    });

    http_.route("POST", "/api/wifi/forget", [this](const HttpRequest&, HttpResponse response) {
        if (!state_.has_wifi()) return response.error(404, "not_found");

        wifi_.forget([this, response](const json& result, WebError error) {
            send_wifi_result(response, result, error);
        });
    });
}

// Thao tác Wi-Fi thành công thì đọc lại mạng ngay để trình duyệt thấy trạng thái mới.
void Application::send_wifi_result(HttpResponse response, const json& result, WebError error)
{
    if (error != WebError::none) return WebFormat::send_wifi_error(response, error);

    response.json(200, result.is_null() ? json::object() : result);
    state_.poll_system();
}

/* ---------------------------------------------------------------------------------------------
 * GET /api/logs
 * ------------------------------------------------------------------------------------------- */

bool Application::valid_log_source(const std::string& source)
{
    return source == "all" || source == "sensor" || source == "mqtt" || source == "ota";
}

void Application::read_logs(const std::string& source, HttpResponse response)
{
    journal_waiters_.emplace_back(source, std::move(response));
    if (journal_ && journal_->running()) return;

    journal_ = std::make_unique<Process>();
    journal_entries_.clear();

    journal_->on_output([this](const std::string& line) { on_journal_line(line); });
    journal_->on_exit([this](const Process::ExitStatus& status) { finish_logs(status.success()); });

    try {
        journal_->start({
            "journalctl", "-o", "json", "-r", "-n", "500", "-p", "warning", "--no-pager",
            "-u", "sensornode-telemetryd.service",
            "-u", "sensornode-otad.service"
        });
    } catch (const std::exception& e) {
        SN_LOG_ERR("api", "journalctl failed to start: %s", e.what());
        finish_logs(false);
    }
}

// Mỗi dòng output là một entry của journal dạng JSON.
void Application::on_journal_line(const std::string& line)
{
    const json entry = json::parse(line, nullptr, false);
    if (!entry.is_object()) return;

    const std::string realtime_us = entry.value("__REALTIME_TIMESTAMP", "0");
    journal_entries_.push_back({
        {"ts", std::stoll(realtime_us) / 1000},
        {"source", log_source_of(entry)},
        {"msg", log_message_of(entry.value("MESSAGE", json()))}
    });
}

void Application::finish_logs(bool journal_ok)
{
    auto waiters = std::move(journal_waiters_);
    journal_waiters_.clear();

    for (auto& [source, response] : waiters) {
        if (!journal_ok) {
            response.error(503, "daemon_unavailable");
            continue;
        }

        json entries = json::array();
        for (const auto& entry : journal_entries_) {
            if (source != "all" && entry["source"] != source) continue;
            entries.push_back(entry);
            if (entries.size() == kMaxLogEntries) break;
        }

        response.json(200, {{"entries", std::move(entries)}});
    }
}

// Phân loại nguồn log để lọc trên web
const char* Application::log_source_of(const json& entry)
{
    const std::string unit = entry.value("_SYSTEMD_UNIT", "");
    if (unit.find("otad") != std::string::npos) return "ota";

    const json& message = entry.contains("MESSAGE") ? entry["MESSAGE"] : json();
    const std::string msg = message.is_string() ? message.get<std::string>() : std::string();
    if (msg.rfind("mqtt:", 0) == 0 || msg.rfind("forward:", 0) == 0) return "mqtt";

    return "sensor";
}

// journald ghi MESSAGE dạng mảng byte khi nội dung không phải UTF-8 hợp lệ.
std::string Application::log_message_of(const json& message)
{
    if (message.is_string()) return message.get<std::string>();

    std::string text;
    if (message.is_array()) {
        for (const auto& byte : message) {
            if (byte.is_number_integer()) text.push_back(static_cast<char>(byte.get<int>()));
        }
    }

    return text;
}

} // namespace sensornode::web
