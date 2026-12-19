#pragma once

#include "webd/ipc/daemon_client.h"

namespace sensornode::web {

class PowerModel {
public:
    using ReplyHandler = DaemonClient::ReplyHandler;

    PowerModel();

    PowerModel(const PowerModel&) = delete;
    PowerModel& operator=(const PowerModel&) = delete;

    void start() { client_.start(); }

    void reboot(ReplyHandler on_reply);

private:
    DaemonClient client_;
};

} // namespace sensornode::web
