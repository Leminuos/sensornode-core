#include "otad/application.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/protocol/rpc.h"
#include "common/ipc/socket_paths.h"

#include <sys/epoll.h>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstring>

namespace sensornode::ota {

using nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr auto kTrialPollPeriod = 10s;

} // namespace

Application::Application(const Config& cfg)
    : cfg_(cfg)
    , signals_{SIGTERM, SIGINT, SIGHUP}
    , ota_(cfg.fake_installer, cfg.pending_file)
    , server_("otad", socket_path(kOtaSocket))
    , trial_poll_([this](std::uint64_t) {
        const SystemStatus now = SystemInfo::read();
        if (now.trial_boot()) return;

        SN_LOG_NOTICE("ota", "trial boot finished ustate=%d", now.ustate);
        trial_poll_.stop();
        server_.send_event("system", system_state(now));
    })
    , watchdog_([] { return true; })
{
    ota_.set_force_update(cfg_.force_update);
    ota_.set_upload_dir(cfg_.upload_dir);
    if (cfg_.force_update) SN_LOG_WARN("ota", "force-update enabled: manifests are not compared with sw_version");

    SN_LOG_INFO("ota", "initial state=%s", state_name(ota_.get_state()));
    SN_LOG_INFO("ipc", "listening path=%s", socket_path(kOtaSocket).c_str());

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    server_.add_state("ota",      [this] { return ota_state(); });
    server_.add_state("manifest", [this] { return manifest_state(); });
    server_.add_state("rollback", [this] { return rollback_state(); });
    server_.add_state("system",   [this] { return system_state(SystemInfo::read()); });
    server_.add_state("mqtt",     [this] { return mqtt_state(); });

    server_.add_method("install", [this](const RpcRequest& request) { handle_install(request); });
    server_.add_method("reboot", [this](const RpcRequest& request) {
        const OtaError err = ota_.reboot();

        if (err == OtaError::none)
            server_.send_response(request, RpcResponse::ok());
        else
            server_.send_response(request, RpcResponse::fail(error_code(err)));
    });
    server_.add_method("dismiss_rollback", [this](const RpcRequest& request) {
        ota_.dismiss_rollback();
        server_.send_response(request, RpcResponse::ok());
    });

    ota_.on_ota_changed([this] {
        server_.send_state_event("ota");
        update_status();
    });
    ota_.on_manifest_changed([this] { server_.send_state_event("manifest"); });
    ota_.on_rollback_changed([this] { server_.send_state_event("rollback"); });

    use_broker(cfg_.mqtt_host, cfg_.mqtt_port);
    if (!mqtt_) SN_LOG_INFO("mqtt", "disabled reason=\"no --mqtt-host\"");

    settings_ = std::make_unique<UnixClient>(socket_path(kSettingsSocket));
    settings_->on_connect([this]() {
        const json params = {{"sections", {"settings"}}};
        settings_->send(rpc::to_line(rpc::make_request("settings", "get_state", params)));
    });
    settings_->on_line([this](const std::string& line) { on_settings(line); });
    settings_->start();

    if (ota_.get_boot().trial_boot()) trial_poll_.start_periodic(kTrialPollPeriod);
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
    json state;
    if (type == "response" && msg.value("request_id", json()) == "settings") {
        const json result = msg.value("result", json());
        if (result.is_object()) state = result.value("settings", json());
    }
    else if (type == "event" && msg.value("event", json()) == "settings") {
        state = msg.value("data", json());
    }
    if (!state.is_object()) return;

    const json values = state.value("values", json());
    if (!values.is_object()) return;

    const json host = values.value("mqtt_host", json());
    const json port = values.value("mqtt_port", json());
    if (!host.is_string() || host.get_ref<const std::string&>().empty()) use_broker(cfg_.mqtt_host, cfg_.mqtt_port);
    else use_broker(host.get<std::string>(), port.is_number_integer() ? port.get<int>() : 1883);
}

json Application::system_state(const SystemStatus& status) const
{
    json boot_state = nullptr;
    if (status.ustate == 0)           boot_state = "committed";
    else if (status.reboot_pending()) boot_state = "pending_reboot";
    else if (status.trial_boot())     boot_state = "trial";

    return {
        {"sw_version",   status.sw_version.empty()   ? json(nullptr) : json(status.sw_version)},
        {"running_slot", status.running_slot.empty() ? json(nullptr) : json(status.running_slot)},
        {"active_slot",  status.active_slot.empty()  ? json(nullptr) : json(status.active_slot)},
        {"boot_state",   boot_state},
        {"ustate",       status.ustate < 0     ? json(nullptr) : json(status.ustate)},
        {"boot_count",   status.boot_count < 0 ? json(nullptr) : json(status.boot_count)},
        {"boot_limit",   status.boot_limit < 0 ? json(nullptr) : json(status.boot_limit)},
    };
}

json Application::ota_state() const
{
    json percent = nullptr;
    const OtaState state = ota_.get_state();
    if (state == OtaState::downloading || state == OtaState::installing) percent = ota_.get_percent();
    if (state == OtaState::installed || state == OtaState::rebooting)    percent = 100;

    const std::string& error   = ota_.get_error();
    const std::string& source  = ota_.get_install_source();
    const std::string& version = ota_.get_install_version();
    return {
        {"state",   state_name(state)},
        {"percent", percent},
        {"source",  source.empty() ? json(nullptr) : json(source)},
        {"version", version.empty() ? json(nullptr) : json(version)},
        {"url",     source == "server" ? json(ota_.get_install_url()) : json(nullptr)},
        {"error",   error.empty() ? json(nullptr) : json(error)},
    };
}

json Application::manifest_state() const
{
    const Manifest& manifest = ota_.get_manifest();
    if (manifest.version.empty()) return nullptr;
    return {
        {"version", manifest.version},
        {"url",     manifest.url},
        {"size",    manifest.size > 0 ? json(manifest.size) : json(nullptr)},
        {"sha256",  manifest.sha256.empty() ? json(nullptr) : json(manifest.sha256)},
    };
}

json Application::rollback_state() const
{
    const std::string& version = ota_.get_rolled_back();
    if (version.empty()) return nullptr;
    return {{"version", version}};
}

json Application::mqtt_state() const
{
    const char* state = !mqtt_ ? "disabled" : mqtt_->connected() ? "connected" : "disconnected";
    return {{"state", state}};
}

void Application::handle_install(const RpcRequest& request)
{
    OtaError err        = OtaError::none;
    const json& params  = request.params;
    const bool has_url  = params.contains("url");
    const bool has_file = params.contains("file");

    if (has_url && has_file) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    if (has_file) {
        const json& file = params.at("file");
        if (!file.is_string() || file.get_ref<const std::string&>().empty()) {
            server_.send_response(request, RpcResponse::fail("invalid_params"));
            return;
        }

        std::string version;
        if (params.contains("version")) {
            const json& v = params.at("version");
            if (!v.is_string() || v.get_ref<const std::string&>().empty()) {
                server_.send_response(request, RpcResponse::fail("invalid_params"));
                return;
            }
            version = v.get<std::string>();
        }
        err = ota_.install_file(file.get<std::string>(), version);
    }
    else if (has_url) {
        const json& url = params.at("url");
        if (!url.is_string() || url.get_ref<const std::string&>().empty()) {
            server_.send_response(request, RpcResponse::fail("invalid_params"));
            return;
        }
        err = ota_.install(url.get<std::string>());
    }
    else {
        err = ota_.install(std::string());
    }

    if (err == OtaError::none)
        server_.send_response(request, RpcResponse::ok());
    else
        server_.send_response(request, RpcResponse::fail(error_code(err)));
}

void Application::update_status()
{
    const std::string state      = std::string("state=") + state_name(ota_.get_state());
    const std::string sw_version = "sw_version=" + ota_.get_boot().sw_version;
    const std::string slot       = "slot=" + ota_.get_boot().running_slot;

    systemd::notify("STATUS=" + state + " " + sw_version + " " + slot);
}

/**
 * Manifest nhận từ MQTT. Hợp lệ và mới hơn bản đang chạy thì giữ, còn lại bỏ manifest đang giữ.
 */
void Application::on_manifest(const std::string& topic, std::string_view payload, bool retained)
{
    if (topic != cfg_.mqtt_topic) return;
    SN_LOG_DEBUG("mqtt", "manifest received retained=%d payload=%s", retained, log::quote(payload).c_str());

    // Payload rỗng là cách xoá retained message trên broker.
    if (payload.empty()) {
        ota_.clear_manifest();
    }
    else {
        ota_.check_new_manifest(payload);
        if (ota_.has_new_manifest()) ota_.set_manifest();
        else ota_.clear_manifest();
    }
}

void Application::use_broker(const std::string& host, int port)
{
    if (host.empty()) return;
    if (mqtt_) {
        if (host == mqtt_->host() && port == mqtt_->port()) return;
        SN_LOG_NOTICE("mqtt", "broker changed host=%s port=%d", host.c_str(), port);
        mqtt_->set_broker(host, port);
        return;
    }

    MqttClient::Options mopts;
    mopts.host      = host;
    mopts.port      = port;
    mopts.client_id = "otad-" + cfg_.node_id;
    mqtt_ = std::make_unique<MqttClient>(mopts);

    mqtt_->subscribe(cfg_.mqtt_topic, 1);

    mqtt_->on_connect([this]() {
        SN_LOG_INFO("mqtt", "connected host=%s port=%d", mqtt_->host().c_str(), mqtt_->port());
        server_.send_state_event("mqtt");
    });

    mqtt_->on_disconnect([this](const char* reason, std::chrono::seconds retry_in) {
        SN_LOG_WARN("mqtt", "disconnected: %s retry_in=%llds", reason, static_cast<long long>(retry_in.count()));
        server_.send_state_event("mqtt");
    });

    mqtt_->on_message([this](const std::string& topic, std::string_view payload, bool retained) {
        on_manifest(topic, payload, retained);
    });

    SN_LOG_INFO("mqtt", "broker host=%s port=%d client_id=%s topic=%s", host.c_str(), port, mopts.client_id.c_str(), cfg_.mqtt_topic.c_str());
    mqtt_->start();
}

} // namespace sensornode::ota
