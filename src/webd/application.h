#pragma once

#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/core/timer.h"
#include "webd/api/data_api.h"
#include "webd/api/ota_api.h"
#include "webd/api/settings_api.h"
#include "webd/api/system_api.h"
#include "webd/api/wifi_api.h"
#include "webd/history.h"
#include "webd/http_server.h"
#include "webd/model/network_model.h"
#include "webd/model/ota_model.h"
#include "webd/model/power_model.h"
#include "webd/model/settings_model.h"
#include "webd/model/telemetry_model.h"
#include "webd/wifi.h"

#include <nlohmann/json.hpp>

#include <string>

namespace sensornode::web {

struct Config {
    std::string bind             = "0.0.0.0";
    int         port             = 80;
    std::string db_path          = "/data/telemetry/telemetry.db";
    std::string upload_dir       = "/var/lib/sensornode-ota/upload";
};

/**
 * Tạo các model (model/), phát SSE khi model đổi và tạo các nhóm route (api/)
 */
class Application {
public:
    explicit Application(const Config& cfg);
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void run();

private:
    void on_signal(int signo);

    nlohmann::json snapshot() const;  // data của event state và GET /api/state

    SignalFd        signals_;
    HttpServer      http_;
    History         history_;
    nlohmann::json  device_;

    TelemetryModel  telemetry_;
    SettingsModel   settings_;
    OtaModel        ota_;
    PowerModel      power_;
    Wifi            wifi_;
    NetworkModel    network_;

    DataApi         data_api_;
    SystemApi       system_api_;
    SettingsApi     settings_api_;
    OtaApi          ota_api_;
    WifiApi         wifi_api_;

    Timer           ping_timer_;
    Watchdog        watchdog_;
};

} // namespace sensornode::web
