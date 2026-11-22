#pragma once

#include "telemetryd/error.h"
#include "telemetryd/sensors.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace sensornode {

constexpr std::chrono::milliseconds kMinInterval{1000};
constexpr std::chrono::milliseconds kMaxInterval{3600000};

using IntervalSetter = std::function<void(std::chrono::milliseconds)>;

struct MqttStatus {
    const char*  state = "disabled";
    std::string  host;                  // rỗng khi MQTT tắt
    int          port  = 0;
    std::int64_t queued = -1;           // mẫu chưa được broker xác nhận, -1 nếu không biết
    std::int64_t last_publish_ms = 0;   // 0 nếu chưa gửi được mẫu nào
};

// Message gửi ngay khi client kết nối
std::string make_hello(std::chrono::milliseconds interval, const std::string& node, const std::string& mac, const MqttStatus& mqtt);

// Broadcast khi trạng thái broker, số mẫu chờ gửi hoặc chu kỳ đo đổi.
std::string make_mqtt_event(const MqttStatus& mqtt);
std::string make_interval_event(std::chrono::milliseconds interval);

// Message broadcast sau mỗi lần đo.
std::string make_sample_event(const Sample& sample);

// Payload publish lên MQTT topic telemetry.
std::string make_sample_payload(const Sample& sample);

// mqtt_test trả lời trễ: handle_command điền request, main thử kết nối rồi gửi reply.
struct MqttTestRequest {
    nlohmann::json reply;
    std::string    host;
    int            port = 0;
};

// Xử lý một dòng lệnh từ client và trả về dòng reply. Với mqtt_test hợp lệ thì trả về chuỗi
// rỗng và điền test.
std::string handle_command(const std::string& line, const Sample* latest, const IntervalSetter& set_interval,
                           std::optional<MqttTestRequest>& test);

// Với TelemetryError::mqtt_failed, detail là lý do của libmosquitto và được gửi thay cho tên lỗi.
std::string make_mqtt_test_reply(nlohmann::json reply, const char* detail, telemetry::TelemetryError err);

} // namespace sensornode
