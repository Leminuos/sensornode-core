#include "webd/api/wifi_api.h"

#include "webd/api/http_errors.h"

#include <string>

namespace sensornode::web {

using nlohmann::json;

WifiApi::WifiApi(HttpServer& http, Wifi& wifi, NetworkModel& network) : wifi_(wifi), network_(network) {
    http.route("POST", "/api/wifi/scan", [this](const HttpRequest&, HttpResponse response) {
        if (!network_.has_wifi()) return response.error(404, "not_found");
        wifi_.scan(reply_result(std::move(response)));
    });
    http.route("POST", "/api/wifi/connect", [this](const HttpRequest& req, HttpResponse response) {
        if (!network_.has_wifi()) return response.error(404, "not_found");
        connect(req, std::move(response));
    });
    http.route("POST", "/api/wifi/forget", [this](const HttpRequest&, HttpResponse response) {
        if (!network_.has_wifi()) return response.error(404, "not_found");
        wifi_.forget(reply_result(std::move(response)));
    });
}

void WifiApi::connect(const HttpRequest& req, HttpResponse response) {
    const json body = json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("ssid") || !body["ssid"].is_string() ||
        (body.contains("psk") && !body["psk"].is_string()) ||
        (body.contains("hidden") && !body["hidden"].is_boolean())) {
        return response.error(400, "bad_request");
    }
    wifi_.connect(body["ssid"].get<std::string>(), body.value("psk", ""), body.value("hidden", false),
                  reply_result(std::move(response)));
}

/**
 * Thao tác thành công thì đọc lại mạng ngay, để trình duyệt nhận event network không phải chờ lượt poll sau.
 */
Wifi::ResultHandler WifiApi::reply_result(HttpResponse response) {
    return [this, response](const json& result, WebError error) mutable {
        if (error != WebError::none) return send_wifi_error(response, error);
        response.json(200, result.is_null() ? json::object() : result);
        network_.poll();
    };
}

} // namespace sensornode::web
