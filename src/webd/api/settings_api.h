#pragma once

#include "webd/http_server.h"
#include "webd/model/settings_model.h"
#include "webd/model/telemetry_model.h"

namespace sensornode::web {

/**
 * PUT /api/settings, POST /api/settings/reset, PUT /api/mqtt.
 */
class SettingsApi {
public:
    SettingsApi(HttpServer& http, SettingsModel& settings, TelemetryModel& telemetry);

    SettingsApi(const SettingsApi&) = delete;
    SettingsApi& operator=(const SettingsApi&) = delete;

private:
    void put_settings(const HttpRequest& req, HttpResponse response);
    void save_settings(nlohmann::json values, HttpResponse response);
    void reset_settings(HttpResponse response);
    void put_mqtt(const HttpRequest& req, HttpResponse response);

    SettingsModel&  settings_;
    TelemetryModel& telemetry_;
};

} // namespace sensornode::web
