#pragma once

#include "webd/http_server.h"
#include "webd/model/ota_model.h"

#include <memory>
#include <string>

namespace sensornode::web {

/**
 * POST /api/ota/check, /api/ota/install, /api/ota/reboot, /api/ota/rollback/dismiss, /api/ota/upload.
 */
class OtaApi {
public:
    OtaApi(HttpServer& http, OtaModel& ota, std::string upload_dir);

    OtaApi(const OtaApi&) = delete;
    OtaApi& operator=(const OtaApi&) = delete;

private:
    void check(HttpResponse response);
    void install(const HttpRequest& req, HttpResponse response);
    std::unique_ptr<UploadSink> open_upload(const HttpRequest& req, HttpResponse& response);

    DaemonClient::ReplyHandler reply_empty(HttpResponse response);

    OtaModel&   ota_;
    std::string upload_dir_;
    bool        uploading_ = false;
};

} // namespace sensornode::web
