#include "webd/api/ota_api.h"

#include "common/core/log.h"
#include "webd/api/http_errors.h"
#include "webd/api/swu_upload.h"
#include "webd/sysinfo.h"

#include <sys/statvfs.h>

#include <cstdint>
#include <optional>

namespace sensornode::web {

using nlohmann::json;

namespace {

constexpr std::int64_t kMaxUpload     = 128LL * 1024 * 1024;  // file .swu tối đa 128 MB
constexpr std::int64_t kUploadReserve = 8LL * 1024 * 1024;    // chừa 8 MB cho DB và journal

bool enough_space(const std::string& dir, std::int64_t size) {
    struct statvfs fs{};
    if (::statvfs(dir.c_str(), &fs) != 0) return true;  // không đọc được thì để lúc ghi báo lỗi
    const std::int64_t free = static_cast<std::int64_t>(fs.f_bavail) * static_cast<std::int64_t>(fs.f_frsize);
    return free >= size + kUploadReserve;
}

} // namespace

OtaApi::OtaApi(HttpServer& http, OtaModel& ota, std::string upload_dir)
    : ota_(ota), upload_dir_(std::move(upload_dir)) {
    http.route("POST", "/api/ota/check", [this](const HttpRequest&, HttpResponse response) {
        check(std::move(response));
    });

    http.route("POST", "/api/ota/install", [this](const HttpRequest& req, HttpResponse response) {
        install(req, std::move(response));
    });

    http.route("POST", "/api/ota/reboot", [this](const HttpRequest&, HttpResponse response) {
        ota_.reboot(reply_empty(std::move(response)));
    });
    
    http.route("POST", "/api/ota/rollback/dismiss", [this](const HttpRequest&, HttpResponse response) {
        ota_.dismiss_rollback(reply_empty(std::move(response)));
    });
    
    http.upload("/api/ota/upload", [this](const HttpRequest& req, HttpResponse& response) {
        return open_upload(req, response);
    });
}

DaemonClient::ReplyHandler OtaApi::reply_empty(HttpResponse response) {
    return [response](const DaemonClient::Reply& reply) mutable {
        if (reply.ok()) response.json(200, json::object());
        else send_daemon_error(response, reply, {{"invalid_params", 400, "bad_request"}});
    };
}

/**
 * otad luôn giữ manifest mới nhất khi đang nối broker, nên chỉ cần đọc manifest kèm trạng thái MQTT.
 */
void OtaApi::check(HttpResponse response) {
    ota_.check([response](const DaemonClient::Reply& reply) mutable {
        const char* outcome = "failed";
        const json mqtt = reply.ok() ? reply.result.value("mqtt", json()) : json();
        if (mqtt.is_object() && mqtt.value("state", json()) == "connected") {
            outcome = reply.result.value("manifest", json()).is_null() ? "latest" : "available";
        }
        response.json(200, {{"result", outcome}, {"at", wall_ms()}});
    });
}

void OtaApi::install(const HttpRequest& req, HttpResponse response) {
    const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (!body.is_object()) return response.error(400, "bad_request");

    std::optional<std::string> url;
    if (body.contains("url")) {
        if (!body["url"].is_string()) return response.error(400, "bad_request");
        url = body["url"].get<std::string>();
    }
    ota_.install(url, reply_empty(std::move(response)));
}

/**
 * HttpServer gọi hàm này khi nhận xong header. Trả về nullptr là từ chối ngay, không nhận body.
 * Nhận đủ file thì gửi cho otad cài, otad xoá file khi cài xong hoặc cài lỗi.
 */
std::unique_ptr<UploadSink> OtaApi::open_upload(const HttpRequest& req, HttpResponse& response) {
    const std::string state = ota_.web_state();
    if (!ota_.ready()) {
        response.error(503, "daemon_unavailable");
        return nullptr;
    }
    if (uploading_ || state == "downloading" || state == "installing" || state == "done" || state == "rebooting") {
        response.error(409, "busy");
        return nullptr;
    }
    if (req.content_length <= 0 || req.content_length > kMaxUpload) {
        response.error(400, "invalid_file");
        return nullptr;
    }
    if (!enough_space(upload_dir_, req.content_length)) {
        response.error(507, "no_space");
        return nullptr;
    }

    auto file = std::make_shared<SwuFile>(upload_dir_ + "/upload.swu", req.content_length);
    if (!file->open()) {
        response.error(500, "upload_failed");
        return nullptr;
    }
    SN_LOG_NOTICE("api", "upload started size=%lld", static_cast<long long>(file->expected_size()));
    uploading_ = true;

    auto sink = std::make_unique<UploadSink>();
    sink->write = [file](const char* data, std::size_t size) { return file->write(data, size); };
    sink->abort = [this, file]() {
        SN_LOG_WARN("api", "upload aborted received=%lld", static_cast<long long>(file->size()));
        file->discard();
        uploading_ = false;
    };
    sink->finish = [this, file](HttpResponse upload_response) {
        uploading_ = false;
        if (!file->finish()) return upload_response.error(400, "invalid_file");

        const std::string version = file->version();
        if (version.empty()) {
            file->discard();
            return upload_response.error(400, "invalid_file");
        }
        SN_LOG_NOTICE("api", "upload finished size=%lld version=%s", static_cast<long long>(file->size()),
                      version.c_str());

        const std::string checked = valid_swu_version(version) ? version : std::string();
        ota_.install_file(file->path(), checked, [file, upload_response](const DaemonClient::Reply& reply) mutable {
            if (reply.ok()) return upload_response.json(200, json::object());
            file->discard();
            send_daemon_error(upload_response, reply, {{"invalid_params", 400, "invalid_file"}});
        });
    };
    return sink;
}

} // namespace sensornode::web
