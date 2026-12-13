#pragma once

#include "common/core/process.h"
#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/protocol/rpc.h"

#include <string>

namespace sensornode::power {

class Application {
public:
    Application();
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void run();

private:
    void on_signal(int signo);

    void handle_reboot(const RpcRequest& request);
    void finish_reboot(const RpcResponse& response);

    SignalFd    signals_;
    RpcServer   server_;
    Process     reboot_;
    bool        rebooting_ = false;
    RpcRequest  reboot_request_;    // request reboot đang chờ lệnh chạy xong
    Watchdog    watchdog_;
};

} // namespace sensornode::power
