#pragma once

#include "webd/history.h"
#include "webd/ipc/daemon_client.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace sensornode::web {

/**
 * Nói chuyện với telemetryd và giữ trạng thái của nó để trả /api/state và phát SSE.
 * Giữ nguyên các section của telemetryd, chỉ đổi sang định dạng web trong các hàm web_*().
 */
class TelemetryModel {
public:
    using ReplyHandler  = DaemonClient::ReplyHandler;
    using ChangeHandler = std::function<void(const std::string& event, const nlohmann::json& data)>;
    using ReloadHandler = std::function<void()>;

    explicit TelemetryModel(History& history);

    TelemetryModel(const TelemetryModel&) = delete;
    TelemetryModel& operator=(const TelemetryModel&) = delete;

    void on_change(ChangeHandler handler) { on_change_ = std::move(handler); }  // một phần trạng thái đổi
    void on_reload(ReloadHandler handler) { on_reload_ = std::move(handler); }  // vừa đọc lại toàn bộ hoặc mất kết nối
    void start() { client_.start(); }

    void set_interval(std::int64_t interval_ms, ReplyHandler on_reply);

    nlohmann::json        node_id() const;
    nlohmann::json        mac() const;
    const nlohmann::json& latest() const noexcept { return latest_; }
    nlohmann::json        web_telemetry() const;
    nlohmann::json        web_mqtt() const;

private:
    void load_state();
    void on_event(const std::string& event, const nlohmann::json& data);
    nlohmann::json web_sensors() const;
    bool update_sensors(const nlohmann::json& section);
    void update_last_ok(const nlohmann::json& sample);

    DaemonClient   client_;
    ChangeHandler  on_change_;
    ReloadHandler  on_reload_;
    History&       history_;
    nlohmann::json node_        = nullptr;  // section node: id, mac
    std::int64_t   interval_ms_ = 0;        // chu kỳ đo, 0 là chưa biết
    nlohmann::json latest_      = nullptr;  // section sample
    nlohmann::json sensors_     = nlohmann::json::object();  // section sensors
    nlohmann::json mqtt_        = nullptr;  // section mqtt
    std::map<std::string, std::int64_t> last_ok_ts_;  // webd tự tính từ sample, telemetryd không gửi
};

} // namespace sensornode::web
