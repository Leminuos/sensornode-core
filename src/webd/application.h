#pragma once

#include "common/core/process.h"
#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "webd/daemon_link.h"
#include "webd/history.h"
#include "webd/http_server.h"
#include "webd/ota_control.h"
#include "webd/settings_control.h"
#include "webd/web_state.h"
#include "webd/wifi.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sensornode::web {

struct Config {
    std::string bind             = "0.0.0.0";
    int         port             = 80;
    std::string db_path          = "/data/telemetry/telemetry.db";
    std::string build;
    std::string upload_dir       = "/var/lib/sensornode-ota/upload";
};

class Application {
public:
    explicit Application(const Config& cfg);
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void run();

private:
    void on_signal(int signo);

    void register_routes();
    void send_wifi_result(HttpResponse response, const nlohmann::json& result, WebError error);

    // GET /api/logs: đọc log cảnh báo của telemetryd và otad bằng journalctl
    void read_logs(const std::string& source, HttpResponse response);
    void on_journal_line(const std::string& line);
    void finish_logs(bool journal_ok);

    static bool        valid_log_source(const std::string& source);
    static const char* log_source_of(const nlohmann::json& entry);
    static std::string log_message_of(const nlohmann::json& message);

    std::string     build_;
    SignalFd        signals_;
    HttpServer      http_;
    History         history_;
    Daemons         daemons_;
    Wifi            wifi_;
    WebState        state_;
    SettingsControl settings_control_;
    OtaControl      ota_control_;
    Watchdog        watchdog_;

    // Request đến trong lúc journalctl đang chạy dùng chung kết quả của lần chạy đó.
    std::unique_ptr<Process>    journal_;
    std::vector<nlohmann::json> journal_entries_;
    std::vector<std::pair<std::string, HttpResponse>> journal_waiters_;    // (source, response) đang chờ
};

} // namespace sensornode::web
