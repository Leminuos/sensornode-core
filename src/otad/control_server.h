#pragma once

#include "common/ipc/unix_server.h"
#include "otad/ota_manager.h"
#include "otad/protocol.h"
#include "otad/system_info.h"

#include <functional>
#include <optional>
#include <string>

namespace sensornode::ota {

// Nối control socket với OtaManager: nhận lệnh, thực thi, gửi reply và event.
class ControlServer {
public:
    using CheckResultHandler = std::function<void(OtaError)>;
    using CheckHandler       = std::function<void(CheckResultHandler on_result)>;

    ControlServer(EventLoop& loop, const std::string& path, const SystemInfo& sys, OtaManager& ota);

    void on_check(CheckHandler handler) { on_check_ = std::move(handler); }

    void broadcast(OtaChange change, const Snapshot& ota);
    void broadcast_system(const SystemStatus& sys);

private:
    std::optional<std::string> execute(UnixServer::ClientId id, const Command& cmd);

    UnixServer        server_;
    const SystemInfo& sys_;
    OtaManager&       ota_;
    CheckHandler      on_check_;
};

} // namespace sensornode::ota
