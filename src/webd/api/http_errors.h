#pragma once

#include "webd/ipc/daemon_client.h"
#include "webd/error.h"
#include "webd/http_server.h"

#include <initializer_list>

namespace sensornode::web {

/**
 * Mã lỗi riêng của một route, dùng thay cho cách đổi mặc định khi daemon trả đúng mã lỗi đó.
 */
struct ErrorOverride {
    const char* daemon_error;
    int         status;
    const char* code;
};

/**
 * Đổi lỗi của daemon sang HTTP:
 *  - không gọi được daemon hoặc hết giờ: 503 daemon_unavailable
 *  - daemon đang bận hoặc trạng thái không cho phép: 409 busy
 *  - invalid_params: 400 invalid_value
 *  - mã lỗi khác: 400 bad_request
 */
void send_daemon_error(HttpResponse& response, const DaemonClient::Reply& reply,
                       std::initializer_list<ErrorOverride> overrides = {});

/**
 * error phải khác none: none không gửi gì cả.
 */
void send_wifi_error(HttpResponse& response, WebError error);

} // namespace sensornode::web
