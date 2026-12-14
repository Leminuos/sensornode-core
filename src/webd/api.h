#pragma once

#include "common/core/process.h"
#include "common/core/timer.h"
#include "webd/daemon_link.h"
#include "webd/history.h"
#include "webd/http_server.h"
#include "webd/sysinfo.h"
#include "webd/wifi.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sensornode::web {

struct Daemons {
    DaemonLink& telemetry;
    DaemonLink& settings;
    DaemonLink& ota;
    DaemonLink& power;
    Wifi&       wifi;
};

class Api {
public:
    struct Options {
        std::string build;  // dev hoặc product
        std::string upload_dir = "/var/lib/sensornode-ota/upload";  // Nơi lưu file .swu upload
    };

    Api(HttpServer& http, History& history, Daemons daemons, Options opts);

    Api(const Api&) = delete;
    Api& operator=(const Api&) = delete;

    void start();

private:
    using Json = nlohmann::json;

    void routes();
    void emit(const char* event, const Json& data);
    void emit_state();

    Json state() const;
    Json web_settings() const;
    Json web_ota() const;
    Json web_rollback() const;
    Json web_telemetry() const;
    Json ota_event() const;

    void on_telemetry(const std::string& event, const Json& data);
    void on_settings(const std::string& event, const Json& data);
    void on_ota(const std::string& event, const Json& data);
    void load_ota_status();
    void refresh_system();
    bool update_sensors(const Json& section);
    void update_last_ok(const Json& sample);
    void poll_system();
    void publish_network(Json net);
    void send_wifi_result(HttpResponse response, const Json& result, WebError error);

    void put_settings(const HttpRequest& req, HttpResponse response);
    void reset_settings(HttpResponse response);
    void ota_command(const std::string& method, Json params, HttpResponse response,
                     std::chrono::milliseconds timeout = std::chrono::seconds(5));
    void restart(HttpResponse response);
    void put_mqtt(const HttpRequest& req, HttpResponse response);
    std::unique_ptr<UploadSink> open_upload(const HttpRequest& req, HttpResponse& response);
    void history(const HttpRequest& req, HttpResponse response);
    void export_rows(const HttpRequest& req, HttpResponse response);
    void logs(const HttpRequest& req, HttpResponse response);
    void finish_logs(bool journal_ok);
    HttpServer& http_;
    History&    history_;
    Daemons     d_;
    Options     opts_;

    Json device_;
    std::int64_t interval_ms_ = 0;  // Chu kỳ đọc cảm biến
    Json latest_   = nullptr;       // Sample mới nhất
    Json sensors_;                  // Trạng thái từng cảm biến
    Json mqtt_     = nullptr;       // Trạng thái MQTT, broker, số sample đang chờ gửi
    Json settings_ = nullptr;
    Json ota_      = nullptr;       // Trạng thái OTA
    Json system_   = nullptr;       // Slot A/B đang chạy, ustate của U-Boot…
    Json network_  = nullptr;       // Ethernet/WiFi, IP, SSID,...
    Json time_     = nullptr;       // Giờ, đồng bộ NTP chưa

    // cache kết quả lịch sử theo từng khoảng thời gian ("24h", "7d"…)
    std::map<std::string, std::pair<std::int64_t, Json>> history_cache_;
    bool uploading_ = false; // đang nhận file OTA, để chỉ cho phép một upload mỗi lúc.

    std::unique_ptr<Process> journal_;
    std::vector<Json>        journal_entries_;
    std::vector<std::pair<std::string, HttpResponse>> journal_waiters_;

    Timer poll_timer_;  // Timer đọc mạng và giờ mỗi 5s
    Timer ping_timer_;  // Timer gửi SSE ping mỗi 5 s.
};

} // namespace sensornode::web
