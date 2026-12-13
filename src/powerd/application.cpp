#include "powerd/application.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/ipc/socket_paths.h"

#include <sys/epoll.h>

#include <cinttypes>
#include <csignal>
#include <cstring>
#include <exception>
#include <vector>

namespace sensornode::power {

using nlohmann::json;

namespace {

const std::vector<std::string> kRebootCmd = {"systemctl", "reboot"};

} // namespace

Application::Application()
    : signals_{SIGTERM, SIGINT, SIGHUP}
    , server_("powerd", socket_path(kPowerSocket))
    , watchdog_([] { return true; })
{
    SN_LOG_INFO("ipc", "listening path=%s", socket_path(kPowerSocket).c_str());

    EventLoop::instance().add(signals_.getfd(), EPOLLIN, [this](std::uint32_t) {
        signals_.drain([this](int signo) { on_signal(signo); });
    });

    reboot_.on_output([](const std::string& line) {
        SN_LOG_INFO("reboot", "%s", line.c_str());
    });

    reboot_.on_exit([this](const Process::ExitStatus& status) {
        if (status.success()) {
            finish_reboot(RpcResponse::ok());
            return;
        }
        SN_LOG_ERR("reboot", "command failed: %s", status.describe().c_str());
        finish_reboot(RpcResponse::fail("reboot_failed"));
    });

    server_.add_state("power", [this] { return json{{"state", rebooting_ ? "rebooting" : "idle"}}; });
    server_.add_method("reboot", [this](const RpcRequest& request) { handle_reboot(request); });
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

/**
 * Response được gửi khi lệnh reboot chạy xong, nên giữ request lại tới lúc đó.
 */
void Application::handle_reboot(const RpcRequest& request)
{
    if (rebooting_) {
        server_.send_response(request, RpcResponse::fail("already_rebooting"));
        return;
    }

    const PeerCred* p = server_.peer(request.client);
    SN_LOG_NOTICE("reboot", "requested cid=%" PRIu64 " pid=%d", request.client, p ? static_cast<int>(p->pid) : -1);

    try {
        reboot_.start(kRebootCmd);
    } catch (const std::exception& e) {
        SN_LOG_ERR("reboot", "spawn failed: %s", e.what());
        server_.send_response(request, RpcResponse::fail("reboot_failed"));
        return;
    }

    rebooting_      = true;
    reboot_request_ = request;
    server_.send_state_event("power");
}

void Application::finish_reboot(const RpcResponse& response)
{
    rebooting_ = false;
    server_.send_response(reboot_request_, response);
    server_.send_state_event("power");
}

} // namespace sensornode::power
