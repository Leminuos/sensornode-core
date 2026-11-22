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
        SysPaths    paths;  // Đường dẫn sysfs/procfs để đọc thông tin hệ thống (interface mạng, nhiệt độ CPU…)
        std::string build;  // dev hoặc product
        std::string journalctl = "journalctl"; // Đường dẫn chương trình journalctl
        std::string upload_dir = "/var/lib/sensornode-ota/upload";  // Nơi lưu file .swu upload
    };

    Api(EventLoop& loop, HttpServer& http, History& history, Daemons daemons, Options opts);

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

    void on_telemetry(const Json& msg);
    void on_settings(const Json& msg);
    void on_ota(const Json& msg);
    void refresh_system();
    bool update_sensors(const Json& sample);
    void poll_system();
    void publish_network(Json net);
    void wifi_reply(Reply reply, const Json& result, WebError error);

    void put_settings(const Request& req, Reply reply);
    void reset_settings(Reply reply);
    void ota_command(Json cmd, Reply reply, std::chrono::milliseconds timeout = std::chrono::seconds(5));
    void restart(Reply reply);
    void put_mqtt(const Request& req, Reply reply);
    void test_mqtt(const Request& req, Reply reply);
    std::unique_ptr<UploadSink> open_upload(const Request& req, Reply& reply);
    void history(const Request& req, Reply reply);
    void export_rows(const Request& req, Reply reply);
    void logs(const Request& req, Reply reply);
    void finish_logs(bool journal_ok);

    EventLoop&  loop_;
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
    std::vector<std::pair<std::string, Reply>> journal_waiters_;

    Timer poll_timer_;  // Timer đọc mạng và giờ mỗi 5s
    Timer ping_timer_;  // Timer gửi SSE ping mỗi 5 s.
};

} // namespace sensornode::web
