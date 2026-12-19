#include "webd/model/power_model.h"

#include "common/ipc/socket_paths.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kRebootWait = 30s;

} // namespace

PowerModel::PowerModel() : client_("powerd", kPowerSocket) {}

void PowerModel::reboot(ReplyHandler on_reply) {
    client_.send_request("reboot", json::object(), std::move(on_reply), kRebootWait);
}

} // namespace sensornode::web
