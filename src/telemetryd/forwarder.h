#pragma once

#include "common/core/timer.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace sensornode {

class EventLoop;
class MqttClient;
class Storage;

// Gửi mẫu từ DB lên broker theo thứ tự ts, con trỏ chỉ tiến khi có PUBACK nên mất
// broker hay restart daemon đều gửi tiếp được từ chỗ dừng.
class Forwarder {
public:
    Forwarder(EventLoop& loop, Storage& storage, MqttClient& mqtt, std::string topic);

    Forwarder(const Forwarder&) = delete;
    Forwarder& operator=(const Forwarder&) = delete;

    void on_sample(std::int64_t ts_ms);     // mẫu vừa được ghi vào DB
    void on_connect();
    void save();

    void on_progress(std::function<void()> handler) { on_progress_ = std::move(handler); }

    std::int64_t acked_ts() const noexcept { return acked_ts_; }
    std::int64_t last_ack_ms() const noexcept { return last_ack_ms_; }   // giờ hệ thống lúc nhận PUBACK gần nhất, 0 nếu chưa có

private:
    struct Inflight {
        int          mid;   // message id của libmosquitto
        std::int64_t ts_ms; // ts của sample này
        bool         acked; // đã nhận PUBACK chưa
    };

    void pump();
    void on_ack(int mid);

    Storage&    storage_;   // Tham chiếu tới DB
    MqttClient& mqtt_;      // Tham chiếu tới MQTT client
    std::string topic_;     // Topic để publish: sensornode/<node_id>/telemetry

    std::int64_t acked_ts_; // broker đã ack tới đây
    std::int64_t sent_ts_;  // đã publish sample tới đây
    std::int64_t latest_ts_ = 0; // sample mới nhất vừa đo
    std::int64_t last_ack_ms_ = 0;
    bool         dirty_     = false;

    std::function<void()> on_progress_;

    std::deque<Inflight> inflight_;
    Timer                save_timer_;
};

} // namespace sensornode
