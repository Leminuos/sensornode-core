#include "settingsd/application.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/ipc/socket_paths.h"

#include <sys/epoll.h>

#include <csignal>
#include <cstring>

namespace sensornode::settings {

using nlohmann::json;

namespace {

constexpr std::size_t kMaxSource = 16;

bool read_source(const json& params, json& source) {
    source = nullptr;
    const auto it = params.find("source");
    if (it == params.end()) return true;
    if (!it->is_string() || it->get_ref<const std::string&>().size() > kMaxSource) return false;
    source = *it;
    return true;
}

} // namespace

Application::Application(const std::string& settings_path)
    : signals_{SIGTERM, SIGINT, SIGHUP}
    , store_(settings_path)
    , server_("settingsd", socket_path(kSettingsSocket))
    , watchdog_([] { return true; })
{
    SN_LOG_INFO("settings", "path=%s", settings_path.c_str());
    SN_LOG_INFO("ipc", "listening path=%s", socket_path(kSettingsSocket).c_str());

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    server_.add_state("settings", [this] { return json{{"values", store_.values()}}; });
    server_.add_method("set",      [this](const RpcRequest& request) { handle_set(request); });
    server_.add_method("set_many", [this](const RpcRequest& request) { handle_set_many(request); });
    server_.add_method("reset",    [this](const RpcRequest& request) { handle_reset(request); });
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

    store_.flush();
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

void Application::send_settings_event(const json& source)
{
    server_.send_event("settings", {
        {"values", store_.values()},
        {"source", source}
    });
}

/**
 * Event settings chỉ gửi khi giá trị thật sự đổi và gửi sau response.
 */
void Application::handle_set(const RpcRequest& request)
{
    const json key   = request.params.value("key", json());
    const auto value = request.params.find("value");
    json source;

    if (!key.is_string()) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }
    if (value == request.params.end()) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }
    if (!read_source(request.params, source)) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    const std::string name = key.get<std::string>();
    const bool changed = store_.values().value(name, json()) != *value;

    const SettingsError err = store_.set(name, *value);
    if (err == SettingsError::unknown_key) {
        server_.send_response(request, RpcResponse::fail("unknown_key"));
        return;
    }
    if (err == SettingsError::invalid_value) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    server_.send_response(request, RpcResponse::ok());
    if (changed) send_settings_event(source);
}

/**
 * Đổi nhiều key trong một lần: hoặc đổi hết hoặc không đổi key nào và chỉ gửi một event settings.
 */
void Application::handle_set_many(const RpcRequest& request)
{
    const json values = request.params.value("values", json());
    json source;

    if (!values.is_object() || values.empty()) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }
    if (!read_source(request.params, source)) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    const json before = store_.values();
    const SettingsError err = store_.set_many(values);
    if (err == SettingsError::unknown_key) {
        server_.send_response(request, RpcResponse::fail("unknown_key"));
        return;
    }
    if (err == SettingsError::invalid_value) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    server_.send_response(request, RpcResponse::ok());
    if (store_.values() != before) send_settings_event(source);
}

/**
 * Lỗi ghi file vẫn để giá trị trong bộ nhớ về mặc định, nên event vẫn được gửi.
 */
void Application::handle_reset(const RpcRequest& request)
{
    json source;
    if (!read_source(request.params, source)) {
        server_.send_response(request, RpcResponse::fail("invalid_params"));
        return;
    }

    const json before = store_.values();
    const bool saved  = store_.reset();
    const bool changed = store_.values() != before;

    if (saved)
        server_.send_response(request, RpcResponse::ok({{"values", store_.values()}}));
    else
        server_.send_response(request, RpcResponse::fail("save_failed"));

    if (changed) send_settings_event(source);
}

} // namespace sensornode::settings
