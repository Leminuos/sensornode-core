#pragma once

#include "webd/daemon_link.h"
#include "webd/http_server.h"
#include "webd/web_state.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <memory>
#include <string>

namespace sensornode::web {

// Lệnh OTA và khởi động lại từ web, gồm cả nhận file .swu upload.
class OtaControl {
public:
    OtaControl(Daemons& daemons, WebState& state, std::string upload_dir);

    OtaControl(const OtaControl&) = delete;
    OtaControl& operator=(const OtaControl&) = delete;

    void check(HttpResponse response);
    void install(const HttpRequest& req, HttpResponse response);
    void reboot(HttpResponse response);
    void dismiss_rollback(HttpResponse response);
    void restart_device(HttpResponse response);

    // Mở upload khi mới có header. nullptr khi từ chối, lý do đã được ghi vào response.
    std::unique_ptr<UploadSink> open_upload(const HttpRequest& req, HttpResponse& response);

private:
    void send_command(const std::string& method, nlohmann::json params, HttpResponse response);

    static std::string swu_version(const std::string& head);
    static bool        valid_version(const std::string& version);

    Daemons&    daemons_;
    WebState&   state_;
    std::string upload_dir_;
    bool        uploading_ = false;     // chỉ cho phép một upload mỗi lúc
};

} // namespace sensornode::web
