#include "webd/application.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "webd/sysinfo.h"

#include <sys/epoll.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kPingPeriod = 5s;

json read_device() {
    json device = SystemInfo::read_device();
    device["boot_ts"] = SystemInfo::boot_time_ms();
    return device;
}

} // namespace

Application::Application(const Config& cfg)
    : signals_{SIGTERM, SIGINT, SIGHUP}
    , history_(cfg.db_path)
    , device_(read_device())
    , telemetry_(history_)
    , network_(wifi_)
    , data_api_(http_, history_, [this]() { return snapshot(); })
    , system_api_(http_, power_, ota_, device_)
    , settings_api_(http_, settings_, telemetry_)
    , ota_api_(http_, ota_, cfg.upload_dir)
    , wifi_api_(http_, wifi_, network_)
    , ping_timer_([this](std::uint64_t) { http_.sse_broadcast("ping", {{"ts", wall_ms()}}); })
    , watchdog_([] { return true; })
{
    http_.sse("/api/events", [this](HttpServer::SseId id) { http_.sse_send(id, "state", snapshot()); });

    const auto send_event    = [this](const std::string& event, const json& data) { http_.sse_broadcast(event, data); };
    const auto send_snapshot = [this]() { http_.sse_broadcast("state", snapshot()); };

    telemetry_.on_change(send_event);
    settings_.on_change(send_event);
    ota_.on_change(send_event);
    network_.on_change(send_event);

    telemetry_.on_reload(send_snapshot);
    settings_.on_reload(send_snapshot);
    ota_.on_reload(send_snapshot);

    http_.listen(cfg.bind, cfg.port);
    SN_LOG_INFO("http", "listening addr=%s port=%d", cfg.bind.c_str(), cfg.port);

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    telemetry_.start();
    settings_.start();
    ota_.start();
    power_.start();
    network_.start();
    ping_timer_.start_periodic(kPingPeriod);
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

json Application::snapshot() const
{
    json device = device_;
    device["node"] = telemetry_.node_id();
    device["mac"]  = telemetry_.mac();
    return {
        {"now",       wall_ms()},
        {"device",    device},
        {"telemetry", telemetry_.web_telemetry()},
        {"latest",    telemetry_.latest()},
        {"mqtt",      telemetry_.web_mqtt()},
        {"settings",  settings_.to_web()},
        {"ota",       ota_.web_ota()},
        {"system",    ota_.system()},
        {"rollback",  ota_.web_rollback()},
        {"network",   network_.network()},
        {"time",      network_.time()},
    };
}

} // namespace sensornode::web
