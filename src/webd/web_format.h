#pragma once

#include "webd/daemon_link.h"
#include "webd/error.h"
#include "webd/http_server.h"

#include <nlohmann/json.hpp>

#include <string>
#include <utility>

namespace sensornode::web {

// Chuyển dữ liệu giữa định dạng của daemon và định dạng mà giao diện web dùng.
class WebFormat {
public:
    // Tên setting: core là tên trong settingsd, web là tên trình duyệt dùng. nullptr khi không có.
    static const char* web_setting_key(const std::string& core);
    static const char* core_setting_key(const std::string& web);

    // Section values của settingsd sang định dạng web, chỉ giữ các key web biết.
    static nlohmann::json settings(const nlohmann::json& values);

    // "off", "1m", "5m", "15m" sang số phút. null khi giá trị không hợp lệ.
    static nlohmann::json dim_to_core(const nlohmann::json& web_value);

    // Section mqtt của telemetryd sang định dạng web.
    static nlohmann::json mqtt(const nlohmann::json& section);

    // Ghi section ota của otad vào ota theo định dạng web.
    static void apply_ota(nlohmann::json& ota, const nlohmann::json& section);

    // Trả lời lỗi khi gọi daemon không thành công.
    static void send_daemon_error(HttpResponse& response, const DaemonLink::Result& result);

    // Trả lời lỗi của một thao tác Wi-Fi.
    static void send_wifi_error(HttpResponse& response, WebError error);

private:
    static const std::pair<const char*, const char*> kSettingKeys[];

    static nlohmann::json dim_to_web(const nlohmann::json& minutes);
    static bool           busy_error(const std::string& code);
};

} // namespace sensornode::web
