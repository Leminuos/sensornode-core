#pragma once

#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/core/timer.h"
#include "common/protocol/rpc.h"
#include "common/ipc/unix_client.h"
#include "common/mqtt/mqtt_client.h"
#include "otad/ota_manager.h"
#include "otad/system_info.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <vector>

namespace sensornode::ota {

struct Config {
    bool        fake_installer  = false;
    bool        force_update    = false;
    std::string pending_file    = "/var/lib/sensornode-ota/pending-version";
    std::string mqtt_host;
    int         mqtt_port       = 1883;
    std::string mqtt_topic      = "ota/latest";
    std::string node_id;
    std::string upload_dir      = "/var/lib/sensornode-ota/upload";
};

class Application {
public:
    explicit Application(const Config& cfg);
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void run();

private:
    void on_signal(int signo);
    void on_settings(const std::string& line);
    void on_manifest(const std::string& topic, std::string_view payload, bool retained);

    void handle_install(const RpcRequest& request);

    nlohmann::json ota_state() const;
    nlohmann::json manifest_state() const;
    nlohmann::json rollback_state() const;
    nlohmann::json mqtt_state() const;
    nlohmann::json system_state(const SystemStatus& status) const;

    void update_status();
    void use_broker(const std::string& host, int port);

    Config       cfg_;
    SignalFd     signals_;
    OtaManager   ota_;
    RpcServer    server_;

    std::unique_ptr<MqttClient> mqtt_;

    Timer trial_poll_;

    Watchdog watchdog_;

    std::unique_ptr<UnixClient> settings_;
};

} // namespace sensornode::ota
