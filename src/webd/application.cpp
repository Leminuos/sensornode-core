#include "webd/application.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/ipc/socket_paths.h"

#include <sys/epoll.h>

#include <csignal>
#include <cstdint>
#include <cstring>

namespace sensornode::web {

namespace {

HttpServer::Options http_options(const Config& cfg) {
    HttpServer::Options opts;
    opts.bind       = cfg.bind;
    opts.port       = cfg.port;
    return opts;
}

Api::Options api_options(const Config& cfg) {
    Api::Options opts;
    opts.build      = cfg.build;
    opts.upload_dir = cfg.upload_dir;
    return opts;
}

} // namespace

Application::Application(const Config& cfg)
    : signals_{SIGTERM, SIGINT, SIGHUP}
    , http_(http_options(cfg))
    , history_(cfg.db_path)
    , telemetry_("telemetryd", kTelemetrySocket)
    , settings_("settingsd", kSettingsSocket)
    , ota_("otad", kOtaSocket)
    , power_("powerd", kPowerSocket)
    , api_(http_, history_, {telemetry_, settings_, ota_, power_, wifi_}, api_options(cfg))
    , watchdog_([] { return true; })
{
    SN_LOG_INFO("http", "listening addr=%s port=%d", cfg.bind.c_str(), cfg.port);

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    api_.start();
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

} // namespace sensornode::web
