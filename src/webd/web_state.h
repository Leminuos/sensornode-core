#pragma once

#include "common/core/timer.h"
#include "webd/daemon_link.h"
#include "webd/history.h"
#include "webd/http_server.h"
#include "webd/wifi.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>

namespace sensornode::web {

/**
 * Trạng thái mà giao diện web hiển thị, ghép từ event của các daemon và thông tin hệ thống.
 * Mỗi khi một phần đổi, WebState phát SSE tới các trình duyệt đang mở /api/events.
 */
class WebState {
public:
    WebState(HttpServer& http, History& history, Wifi& wifi, Daemons& daemons, const std::string& build);

    WebState(const WebState&) = delete;
    WebState& operator=(const WebState&) = delete;

    // Bật timer đọc mạng, giờ và SSE ping.
    void start();

    // Đọc lại mạng và giờ ngay, phát SSE nếu có thay đổi.
    void poll_system();

    nlohmann::json snapshot() const;                // toàn bộ trạng thái, cho /api/state và SSE state
    nlohmann::json web_settings() const;            // settings theo định dạng web
    const nlohmann::json& core_settings() const { return settings_; }
    std::string    ota_state() const;               // state OTA theo định dạng web, rỗng khi chưa biết
    nlohmann::json kernel() const { return device_["kernel"]; }
    bool           has_wifi() const { return network_["wifi"].is_object(); }

    // Ghi lại giá trị mà handler vừa đổi thành công qua daemon.
    void set_interval_ms(std::int64_t interval_ms) { interval_ms_ = interval_ms; }
    void set_core_setting(const std::string& key, const nlohmann::json& value);
    void set_core_settings(const nlohmann::json& values) { settings_ = values; }

private:
    void on_telemetry(const std::string& event, const nlohmann::json& data);
    void on_settings(const std::string& event, const nlohmann::json& data);
    void on_ota(const std::string& event, const nlohmann::json& data);

    void load_telemetry();
    void load_settings();
    void load_ota();
    void refresh_system();

    bool update_sensors(const nlohmann::json& section);
    void update_last_ok(const nlohmann::json& sample);
    void publish_network(nlohmann::json network);

    nlohmann::json web_telemetry() const;
    nlohmann::json web_ota() const;
    nlohmann::json web_rollback() const;
    nlohmann::json ota_event() const;

    void emit(const char* event, const nlohmann::json& data);
    void emit_state();

    HttpServer& http_;
    History&    history_;
    Wifi&       wifi_;
    Daemons&    daemons_;

    nlohmann::json device_;                     // board, build, node id, MAC
    std::int64_t   interval_ms_ = 0;            // chu kỳ đọc cảm biến, 0 khi chưa biết
    nlohmann::json latest_   = nullptr;         // sample mới nhất
    nlohmann::json sensors_;                    // trạng thái từng cảm biến
    nlohmann::json mqtt_     = nullptr;         // trạng thái MQTT, broker, số sample đang chờ gửi
    nlohmann::json settings_ = nullptr;         // settings theo định dạng của settingsd
    nlohmann::json ota_      = nullptr;         // trạng thái OTA theo định dạng web
    nlohmann::json system_   = nullptr;         // slot A/B đang chạy, ustate của U-Boot…
    nlohmann::json network_  = nullptr;         // Ethernet/WiFi, IP, SSID…
    nlohmann::json time_     = nullptr;         // giờ, đồng bộ NTP chưa

    Timer poll_timer_;  // đọc mạng và giờ
    Timer ping_timer_;  // SSE ping
};

} // namespace sensornode::web
