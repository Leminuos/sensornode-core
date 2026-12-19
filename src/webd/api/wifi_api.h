#pragma once

#include "webd/http_server.h"
#include "webd/model/network_model.h"
#include "webd/wifi.h"

namespace sensornode::web {

/**
 * POST /api/wifi/scan, /api/wifi/connect, /api/wifi/forget. Trả 404 khi board không có Wi-Fi.
 */
class WifiApi {
public:
    WifiApi(HttpServer& http, Wifi& wifi, NetworkModel& network);

    WifiApi(const WifiApi&) = delete;
    WifiApi& operator=(const WifiApi&) = delete;

private:
    void connect(const HttpRequest& req, HttpResponse response);
    Wifi::ResultHandler reply_result(HttpResponse response);

    Wifi&         wifi_;
    NetworkModel& network_;
};

} // namespace sensornode::web
