#pragma once

#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/core/timer.h"
#include "common/protocol/rpc.h"
#include "common/ipc/unix_client.h"
#include "common/mqtt/mqtt_client.h"
#include "telemetryd/forwarder.h"
#include "telemetryd/sensors.h"
#include "telemetryd/storage.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace sensornode::telemetry {

struct Config {
    bool        fake_sensors = false;
    std::string i2c_bus      = "/dev/i2c-2";
    std::string db_path      = "/var/lib/sensornode/telemetry.db";
    std::string mqtt_host;
    int         mqtt_port    = 1883;
    std::string node_id;
    std::chrono::milliseconds interval{5000};
};

class Application {
public:
    explicit Application(const Config& cfg);
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void run();

private:
    struct MqttStatus {
        const char*  state = "disabled";
        std::string  host;                  // rỗng khi MQTT tắt
        int          port  = 0;
        std::int64_t queued = -1;           // mẫu chưa được broker xác nhận, -1 nếu không biết
        std::int64_t last_publish_ms = 0;   // 0 nếu chưa gửi được mẫu nào
    };

    struct SensorStatus {
        const char* name;
        const char* state = "inactive";     // inactive, active, error
        int         err   = 0;              // -errno của lần đọc lỗi gần nhất
    };

    void on_signal(int signo);
    void on_settings(const std::string& line);

    void handle_set_interval(const RpcRequest& request);

    MqttStatus mqtt_status();
    nlohmann::json mqtt_state();
    nlohmann::json sensors_state() const;
    void update_sensors(const Sample& sample);
    void update_status();
    void report_mqtt_later();
    void use_broker(const std::string& host, int port);

    void start_measurement();
    void on_measure_done();
    void run_maintenance();
    void apply_interval(std::chrono::milliseconds interval);

    Config                   cfg_;
    SignalFd                 signals_;
    std::unique_ptr<Sensors> sensors_;
    Storage                  storage_;
    std::string              mac_;
    RpcServer                server_;
    SensorStatus             sensor_status_[2] = {{kSht30}, {kBh1750}};

    // ota-confirm-boot đọc sensors= và db= để quyết định commit slot.
    const char* mqtt_state_    = "disabled";
    const char* sensors_state_ = "unknown";
    const char* db_state_      = "unknown";

    std::string                 status_topic_;
    std::string                 telemetry_topic_;
    std::unique_ptr<MqttClient> mqtt_;
    std::unique_ptr<Forwarder>  forwarder_;

    bool  mqtt_report_pending_ = false;
    Timer mqtt_report_;

    bool                      measuring_ = false;
    std::chrono::nanoseconds  last_sample_at_{};
    Sample                    latest_;    // ts_ms = 0 khi chưa đo được mẫu nào
    std::chrono::milliseconds max_sample_gap_{};
    Timer                     measure_done_;
    Timer                     tick_;
    Timer                     maintenance_;
    Watchdog                  watchdog_;

    std::unique_ptr<UnixClient> settings_;
};

} // namespace sensornode::telemetry
