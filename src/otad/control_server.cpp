#include "otad/control_server.h"

#include "common/core/log.h"

#include <cinttypes>

namespace sensornode::ota {

namespace {

UnixServer::Options make_options(const std::string& path) {
    UnixServer::Options opts;
    opts.path = path;
    return opts;
}

} // namespace

ControlServer::ControlServer(EventLoop& loop, const std::string& path, const SystemInfo& sys, OtaManager& ota)
    : server_(loop, make_options(path)), sys_(sys), ota_(ota) {
    SN_LOG_INFO("ipc", "listening path=%s", path.c_str());

    server_.on_connect([this](UnixServer::ClientId id, const PeerCred& peer) {
        SN_LOG_INFO("ipc", "client connected cid=%" PRIu64 " pid=%d uid=%d gid=%d", id,
                    static_cast<int>(peer.pid), static_cast<int>(peer.uid), static_cast<int>(peer.gid));
        server_.send(id, make_hello(ota_.snapshot()));
        return true;
    });

    server_.on_disconnect([](UnixServer::ClientId id, const char* reason) {
        SN_LOG_INFO("ipc", "client disconnected: %s cid=%" PRIu64, reason, id);
    });

    server_.on_line([this](UnixServer::ClientId id, const std::string& line) {
        SN_LOG_DEBUG("ipc", "line received cid=%" PRIu64 " line=%s", id, log::quote(line).c_str());
        if (const auto reply = execute(id, parse_command(line))) server_.send(id, *reply);
    });
}

void ControlServer::broadcast(OtaChange change, const Snapshot& ota) {
    server_.broadcast(make_event(change, ota));
}

void ControlServer::broadcast_system(const SystemStatus& sys) {
    server_.broadcast(make_system_event(sys));
}

std::optional<std::string> ControlServer::execute(UnixServer::ClientId id, const Command& cmd) {
    switch (cmd.type) {
    case CommandType::invalid: return make_reply(cmd, cmd.error);
    case CommandType::ping:    return make_reply(cmd, OtaError::none);
    case CommandType::status:  return make_status_reply(cmd, ota_.snapshot(), sys_.read());
    case CommandType::install:
        return make_reply(cmd, cmd.file.empty() ? ota_.install(cmd.url) : ota_.install_file(cmd.file, cmd.version));
    case CommandType::reboot:  return make_reply(cmd, ota_.reboot());
    case CommandType::dismiss_rollback:
        ota_.dismiss_rollback();
        return make_reply(cmd, OtaError::none);
    case CommandType::check:
        if (!on_check_) return make_check_reply(cmd, ota_.snapshot(), OtaError::mqtt_unavailable);
        // Client có thể đã ngắt kết nối khi on_result được gọi, send() tự bỏ qua id không còn.
        on_check_([this, id, cmd](OtaError err) { server_.send(id, make_check_reply(cmd, ota_.snapshot(), err)); });
        return std::nullopt;
    }
    return make_reply(cmd, OtaError::unknown_command);
}

} // namespace sensornode::ota
