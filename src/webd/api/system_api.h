#pragma once

#include "webd/api/journal.h"
#include "webd/http_server.h"
#include "webd/model/ota_model.h"
#include "webd/model/power_model.h"

#include <nlohmann/json.hpp>

#include <string>

namespace sensornode::web {

/**
 * GET /api/system, POST /api/system/restart, GET /api/logs.
 */
class SystemApi {
public:
    SystemApi(HttpServer& http, PowerModel& power, const OtaModel& ota, const nlohmann::json& device);

    SystemApi(const SystemApi&) = delete;
    SystemApi& operator=(const SystemApi&) = delete;

private:
    void get_system(HttpResponse response);
    void restart(HttpResponse response);
    void get_logs(const HttpRequest& req, HttpResponse response);

    PowerModel&          power_;
    const OtaModel&       ota_;
    const nlohmann::json& device_;
    Journal               journal_;
};

} // namespace sensornode::web
