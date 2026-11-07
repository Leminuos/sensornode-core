#pragma once

#include "common/process.h"
#include "common/timer.h"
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
        SysPaths    paths;
        std::string build;                      // "dev" hoặc "product"
        std::string journalctl = "journalctl";
        std::string upload_dir = "/var/lib/sensornode-ota/upload";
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
    void wifi_reply(Reply reply, const std::string& error, const Json& result);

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
    void finish_logs(bool ok);

    EventLoop&  loop_;
    HttpServer& http_;
    History&    history_;
    Daemons     d_;
    Options     opts_;

    Json device_;
    std::int64_t interval_ms_ = 0;
    Json latest_   = nullptr;
    Json sensors_;
    Json mqtt_     = nullptr;
    Json settings_ = nullptr;
    Json ota_      = nullptr;
    Json system_   = nullptr;
    Json network_  = nullptr;
    Json time_     = nullptr;

    std::map<std::string, std::pair<std::int64_t, Json>> history_cache_;
    bool uploading_ = false;

    std::unique_ptr<Process> journal_;
    std::vector<Json>        journal_entries_;
    std::vector<std::pair<std::string, Reply>> journal_waiters_;

    Timer poll_timer_;
    Timer ping_timer_;
};

} // namespace sensornode::web
