#include "telemetryd/application.h"

#include "common/core/device_id.h"
#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/protocol/rpc.h"
#include "common/ipc/socket_paths.h"

#include <sys/epoll.h>

#include <cinttypes>
#include <csignal>
#include <cstring>

namespace sensornode::telemetry {

using nlohmann::json;

namespace {

constexpr std::chrono::milliseconds kMinInterval{1000};
constexpr std::chrono::milliseconds kMaxInterval{3600000};
constexpr const char*               kSettingsStateId = "settings";

std::chrono::milliseconds sample_gap(std::chrono::milliseconds interval) {
    return 3 * interval + kMeasureTime;
}

} // namespace

Application::Application(const Config& cfg)
    : cfg_(cfg)
    , signals_{SIGTERM, SIGINT, SIGHUP}
    , storage_(cfg.db_path)
    , server_("telemetryd", socket_path(kTelemetrySocket))
    , mqtt_report_([this](std::uint64_t) {
        mqtt_report_pending_ = false;
        server_.send_state_event("mqtt");
    })
    , measure_done_([this](std::uint64_t) { on_measure_done(); })
    , tick_([this](std::uint64_t expirations) {
        if (expirations > 1) {
            SN_LOG_WARN("main", "ticks missed count=%" PRIu64 " interval=%lldms",
                        expirations - 1, static_cast<long long>(cfg_.interval.count()));
        }
        start_measurement();
    })
    , maintenance_([this](std::uint64_t) { run_maintenance(); })
    , watchdog_([this] { return monotonic_now() - last_sample_at_ < max_sample_gap_; })
{
    sensors_         = cfg_.fake_sensors ? make_fake_sensors() : make_i2c_sensors(cfg_.i2c_bus);
    mac_             = primary_mac();
    mqtt_state_      = cfg_.mqtt_host.empty() ? "disabled" : "connecting";
    status_topic_    = "sensornode/" + cfg_.node_id + "/status";
    telemetry_topic_ = "sensornode/" + cfg_.node_id + "/telemetry";
    last_sample_at_  = monotonic_now();
    max_sample_gap_  = sample_gap(cfg_.interval);

    SN_LOG_INFO("db", "opened path=%s", cfg_.db_path.c_str());
    SN_LOG_INFO("ipc", "listening path=%s", socket_path(kTelemetrySocket).c_str());

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    server_.add_state("node", [this] {
        return json{{"id", cfg_.node_id}, {"mac", mac_.empty() ? json(nullptr) : json(mac_)}};
    });
    server_.add_state("sampling", [this] { return json{{"interval_ms", cfg_.interval.count()}}; });
    server_.add_state("mqtt",     [this] { return mqtt_state(); });
    server_.add_state("sample",   [this] { return latest_.ts_ms == 0 ? json(nullptr) : sample_to_json(latest_); });
    server_.add_state("sensors",  [this] { return sensors_state(); });

    server_.add_method("set_interval", [this](const RpcRequest& request) { handle_set_interval(request); });

    use_broker(cfg_.mqtt_host, cfg_.mqtt_port);
    if (!mqtt_) SN_LOG_INFO("mqtt", "disabled reason=\"no --mqtt-host\"");

    start_measurement();
    tick_.start_periodic(cfg_.interval);
    run_maintenance();
    maintenance_.start_periodic(kMaintenanceInterval);

    settings_ = std::make_unique<UnixClient>(socket_path(kSettingsSocket));
    settings_->on_connect([this]() {
        const json params = {{"sections", {"settings"}}};
        settings_->send(rpc::to_line(rpc::make_request(kSettingsStateId, "get_state", params)));
    });
    settings_->on_line([this](const std::string& line) { on_settings(line); });
    settings_->start();
}

Application::~Application()
{
    EventLoop::instance().remove(signals_.getfd());
}

void Application::run()
{
    SN_LOG_NOTICE("main", "ready");
    systemd::notify("READY=1");
    update_status();
    EventLoop::instance().run();

    if (mqtt_) mqtt_->stop();
    if (forwarder_) forwarder_->save();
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

void Application::on_settings(const std::string& line)
{
    const json msg = json::parse(line, nullptr, false);
    if (msg.is_discarded() || !msg.is_object()) return;

    const json type = msg.value("type", json());
    json section;
    if (type == "response" && msg.value("request_id", json()) == kSettingsStateId) {
        const json result = msg.value("result", json());
        if (result.is_object()) section = result.value("settings", json());
    } else if (type == "event" && msg.value("event", json()) == "settings") {
        section = msg.value("data", json());
    }
    if (!section.is_object()) return;

    const json values = section.value("values", json());
    if (!values.is_object()) return;

    if (type == "response") {
        const auto value = values.find("sampling_period_s");
        if (value != values.end() && value->is_number_integer()) {
            const auto interval = std::chrono::milliseconds{value->get<long long>() * 1000};
            if (interval >= kMinInterval && interval <= kMaxInterval) apply_interval(interval);
        }
    }

    const json host = values.value("mqtt_host", json());
    const json port = values.value("mqtt_port", json());
    if (!host.is_string() || host.get_ref<const std::string&>().empty()) use_broker(cfg_.mqtt_host, cfg_.mqtt_port);
    else use_broker(host.get<std::string>(), port.is_number_integer() ? port.get<int>() : 1883);
}

void Application::handle_set_interval(const RpcRequest& request)
{
    const json value = request.params.value("interval_ms", json());
    if (!value.is_number_integer() ||
        value.get<long long>() < kMinInterval.count() || value.get<long long>() > kMaxInterval.count()) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    apply_interval(std::chrono::milliseconds{value.get<long long>()});
    server_.send_response(request, RpcResponse::ok());
}

Application::MqttStatus Application::mqtt_status()
{
    MqttStatus st;
    st.state = mqtt_state_;
    if (!forwarder_) return st;
    st.host            = mqtt_->host();
    st.port            = mqtt_->port();
    st.queued          = storage_.count_after(forwarder_->acked_ts());
    st.last_publish_ms = forwarder_->last_ack_ms();
    return st;
}

json Application::mqtt_state()
{
    const MqttStatus mqtt = mqtt_status();
    return {
        {"state",           mqtt.state},
        {"broker",          mqtt.host.empty() ? json(nullptr) : json{{"host", mqtt.host}, {"port", mqtt.port}}},
        {"queued",          mqtt.queued < 0 ? json(nullptr) : json(mqtt.queued)},
        {"last_publish_ts", mqtt.last_publish_ms > 0 ? json(mqtt.last_publish_ms) : json(nullptr)},
    };
}

json Application::sensors_state() const
{
    json section = json::object();
    for (const SensorStatus& sensor : sensor_status_) {
        const json error = sensor.err != 0 ? json(sensor_error_code(sensor.err)) : json(nullptr);
        section[sensor.name] = {{"state", sensor.state}, {"error", error}};
    }
    return section;
}

void Application::update_sensors(const Sample& sample)
{
    bool changed = false;
    for (SensorStatus& sensor : sensor_status_) {
        const int err = sample.error_of(sensor.name);
        const char* state = err != 0 ? "error" : "active";
        if (std::strcmp(state, sensor.state) != 0 ||
            (err != 0 && std::strcmp(sensor_error_code(err), sensor_error_code(sensor.err)) != 0)) {
            changed = true;
        }
        sensor.state = state;
        sensor.err   = err;
    }
    if (changed) server_.send_state_event("sensors");
}

void Application::update_status()
{
    systemd::notify("STATUS=interval=" + std::to_string(cfg_.interval.count()) + "ms mqtt=" + mqtt_state_ +
                    " sensors=" + sensors_state_ + " db=" + db_state_);
}

void Application::report_mqtt_later()
{
    if (mqtt_report_pending_) return;
    mqtt_report_pending_ = true;
    mqtt_report_.start_oneshot(std::chrono::seconds(1));
}

void Application::use_broker(const std::string& host, int port)
{
    if (host.empty()) return;
    if (mqtt_) {
        if (host == mqtt_->host() && port == mqtt_->port()) return;
        SN_LOG_NOTICE("mqtt", "broker changed host=%s port=%d", host.c_str(), port);
        mqtt_->set_broker(host, port);
        mqtt_state_ = "connecting";
        update_status();
        server_.send_state_event("mqtt");
        return;
    }

    MqttClient::Options mopts;
    mopts.host         = host;
    mopts.port         = port;
    mopts.client_id    = "telemetryd-" + cfg_.node_id;
    mopts.will_topic   = status_topic_;
    mopts.will_payload = "offline";
    mqtt_      = std::make_unique<MqttClient>(mopts);
    forwarder_ = std::make_unique<Forwarder>(storage_, *mqtt_, telemetry_topic_);
    forwarder_->on_progress([this]() { report_mqtt_later(); });

    mqtt_->on_connect([this]() {
        SN_LOG_INFO("mqtt", "connected host=%s port=%d", mqtt_->host().c_str(), mqtt_->port());
        mqtt_->publish(status_topic_, "online", 1, true);
        forwarder_->on_connect();
        mqtt_state_ = "connected";
        update_status();
        server_.send_state_event("mqtt");
    });

    mqtt_->on_disconnect([this](const char* reason, std::chrono::seconds retry_in) {
        SN_LOG_WARN("mqtt", "disconnected: %s retry_in=%llds", reason, static_cast<long long>(retry_in.count()));
        mqtt_state_ = "disconnected";
        update_status();
        server_.send_state_event("mqtt");
    });

    SN_LOG_INFO("mqtt", "broker host=%s port=%d client_id=%s topic=sensornode/%s/#",
                host.c_str(), port, mopts.client_id.c_str(), cfg_.node_id.c_str());
    
    mqtt_->start();
    mqtt_state_ = "connecting";
}

void Application::start_measurement()
{
    if (measuring_) {
        SN_LOG_WARN("sensor", "tick skipped: previous measurement still running");
        return;
    }

    sensors_->start();
    measuring_ = true;
    measure_done_.start_oneshot(kMeasureTime);
}

void Application::on_measure_done()
{
    measuring_      = false;
    last_sample_at_ = monotonic_now();

    Sample s;
    s.ts_ms = wall_now_ms();
    sensors_->fetch(s);
    SN_LOG_DEBUG("sensor", "sample ts_ms=%" PRId64 " temp_c=%.2f humi_rh=%.2f lux=%.2f", s.ts_ms, s.temp_c, s.humi_rh, s.lux);

    const bool stored = storage_.insert(s);
    if (!stored) {
        SN_LOG_ERR("db", "insert failed: %s ts_ms=%" PRId64, storage_.errmsg(), s.ts_ms);
    }

    const char* new_sensors = s.errors.empty() ? "ok" : "error";
    const char* new_db      = stored ? "ok" : "error";
    if (std::strcmp(new_sensors, sensors_state_) != 0 || std::strcmp(new_db, db_state_) != 0) {
        sensors_state_ = new_sensors;
        db_state_      = new_db;
        update_status();
    }

    server_.send_event("sample", sample_to_json(s));
    update_sensors(s);

    if (forwarder_ && stored) {
        forwarder_->on_sample(s.ts_ms);
    } else if (mqtt_) {
        mqtt_->publish(telemetry_topic_, make_sample_payload(s), 1, false);
    }

    latest_ = std::move(s);
}

void Application::run_maintenance()
{
    const auto t0 = monotonic_now();
    MaintenanceStats st;
    if (!storage_.maintenance(wall_now_ms(), st)) {
        SN_LOG_ERR("db", "maintenance failed: %s", storage_.errmsg());
        return;
    }
    
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(monotonic_now() - t0).count();
    SN_LOG_INFO("db", "maintenance done hours_aggregated=%d raw_purged=%d hourly_purged=%d took=%lldms",
                st.hours_aggregated, st.raw_purged, st.hourly_purged, static_cast<long long>(ms));
}

void Application::apply_interval(std::chrono::milliseconds interval)
{
    if (interval == cfg_.interval) return;
    SN_LOG_NOTICE("main", "interval changed from=%lldms to=%lldms",
                  static_cast<long long>(cfg_.interval.count()), static_cast<long long>(interval.count()));
    cfg_.interval   = interval;
    max_sample_gap_ = sample_gap(interval);
    tick_.start_periodic(interval);
    update_status();
    server_.send_state_event("sampling");
}

} // namespace sensornode::telemetry
