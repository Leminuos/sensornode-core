#pragma once

#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/protocol/rpc.h"
#include "settingsd/store.h"

#include <string>

namespace sensornode::settings {

class Application {
public:
    explicit Application(const std::string& settings_path = "/var/lib/sensornode-settings/settings.json");
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void run();

private:
    void on_signal(int signo);

    void handle_set(const RpcRequest& request);
    void handle_set_many(const RpcRequest& request);
    void handle_reset(const RpcRequest& request);
    void send_settings_event(const nlohmann::json& source);

    SignalFd  signals_;
    Store     store_;
    RpcServer server_;
    Watchdog  watchdog_;
};

} // namespace sensornode::settings
