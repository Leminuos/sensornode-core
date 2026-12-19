#include "webd/api/http_errors.h"

#include <string>

namespace sensornode::web {

namespace {

bool busy_error(const std::string& error) {
    return error == "busy" || error == "reboot_pending" || error == "trial_boot" || error == "already_rebooting" ||
           error == "nothing_installed";
}

} // namespace

void send_daemon_error(HttpResponse& response, const DaemonClient::Reply& reply,
                       std::initializer_list<ErrorOverride> overrides) {
    if (reply.status != DaemonClient::Status::rejected) return response.error(503, "daemon_unavailable");

    for (const ErrorOverride& entry : overrides) {
        if (reply.error == entry.daemon_error) return response.error(entry.status, entry.code);
    }
    if (busy_error(reply.error))              response.error(409, "busy");
    else if (reply.error == "invalid_params") response.error(400, "invalid_value");
    else                                      response.error(400, "bad_request");
}

void send_wifi_error(HttpResponse& response, WebError error) {
    switch (error) {
    case WebError::none:          return;
    case WebError::unavailable:   return response.error(503, "daemon_unavailable");
    case WebError::busy:          return response.error(409, "busy");
    case WebError::timeout:       return response.error(504, "timeout");
    case WebError::auth_failed:   return response.error(400, "auth_failed");
    case WebError::rejected:
    case WebError::invalid_value: return response.error(400, "invalid_value");
    }
}

} // namespace sensornode::web
