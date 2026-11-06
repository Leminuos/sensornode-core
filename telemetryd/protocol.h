#pragma once

#include "telemetryd/sensors.h"

#include <chrono>
#include <functional>
#include <string>

namespace sensornode {

constexpr std::chrono::milliseconds kMinInterval{1000};
constexpr std::chrono::milliseconds kMaxInterval{3600000};

using IntervalSetter = std::function<void(std::chrono::milliseconds)>;

// Message gửi ngay khi client kết nối
std::string make_hello(std::chrono::milliseconds interval, const std::string& node, const std::string& mac, const char* mqtt);

// Broadcast khi trạng thái kết nối broker hoặc chu kỳ đo đổi.
std::string make_mqtt_event(const char* state);
std::string make_interval_event(std::chrono::milliseconds interval);

// Message broadcast sau mỗi lần đo.
std::string make_sample_event(const Sample& s);

// Payload publish lên MQTT topic telemetry.
std::string make_sample_payload(const Sample& s);

// Xử lý một dòng lệnh từ client và trả về dòng reply
std::string handle_command(const std::string& line, const Sample* latest, const IntervalSetter& set_interval);

} // namespace sensornode
