#include "webd/model/network_model.h"

#include "webd/sysinfo.h"

#include <utility>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kPollPeriod = 5s;

} // namespace

NetworkModel::NetworkModel(Wifi& wifi)
    : wifi_(wifi),
      poll_timer_([this](std::uint64_t) { poll(); }),
      network_(SystemInfo::read_network()),
      time_(SystemInfo::read_time()) {}

void NetworkModel::start() {
    if (has_wifi()) wifi_.start();
    poll_timer_.start_periodic(kPollPeriod);
}

bool NetworkModel::has_wifi() const {
    return network_.is_object() && network_.value("wifi", json()).is_object();
}

/**
 * sysfs chỉ cho biết link và IP. Tên mạng, tín hiệu và kiểu bảo mật phải hỏi wpa_supplicant.
 */
void NetworkModel::poll() {
    json network = SystemInfo::read_network();
    if (network["wifi"].is_object() && wifi_.available()) {
        wifi_.status([this, network](const json& status) mutable {
            if (status.is_object()) {
                json& wifi = network["wifi"];
                wifi["connected"] = status["connected"].get<bool>() && wifi["connected"].get<bool>();
                for (const char* key : {"ssid", "signal_dbm", "security"}) wifi[key] = status.value(key, json());
            }
            publish_network(std::move(network));
        });
    } else {
        publish_network(std::move(network));
    }

    json time = SystemInfo::read_time();
    if (time != time_) {
        time_ = std::move(time);
        on_change_("time", time_);
    }
}

void NetworkModel::publish_network(json network) {
    if (network == network_) return;
    network_ = std::move(network);
    on_change_("network", network_);
}

} // namespace sensornode::web
