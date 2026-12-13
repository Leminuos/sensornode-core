#pragma once

#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "webd/api.h"
#include "webd/daemon_link.h"
#include "webd/history.h"
#include "webd/http_server.h"
#include "webd/sysinfo.h"
#include "webd/wifi.h"

#include <string>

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

    SignalFd   signals_;
    HttpServer http_;
    History    history_;
    DaemonLink telemetry_;
    DaemonLink settings_;
    DaemonLink ota_;
    DaemonLink power_;
    Wifi       wifi_;
    Api        api_;
    Watchdog   watchdog_;
};

} // namespace sensornode::web
