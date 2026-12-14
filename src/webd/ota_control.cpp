#include "webd/ota_control.h"

#include "common/core/log.h"
#include "webd/web_format.h"
#include "webd/sysinfo.h"

#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto         kRestartWait   = 30s;
constexpr std::int64_t kMaxUpload     = 128LL * 1024 * 1024;   // file .swu tối đa 128 MB
constexpr std::int64_t kUploadReserve = 8LL * 1024 * 1024;     // 8 MB cho DB và journal
constexpr std::size_t  kSwuHead       = 64 * 1024;             // 64 KB đầu file để đọc version

// File .swu đang được ghi, dùng chung giữa write, finish và abort của UploadSink.
struct UploadFile {
    int          fd = -1;
    std::string  path;
    std::string  head;          // phần đầu file, để đọc version
    std::int64_t size     = 0;
    std::int64_t expected = 0;  // Content-Length

    ~UploadFile() {
        if (fd >= 0) ::close(fd);
    }

    void discard() {
        if (fd >= 0) ::close(fd);
        fd = -1;
        ::unlink(path.c_str());
    }
};

} // namespace

OtaControl::OtaControl(Daemons& daemons, WebState& state, std::string upload_dir)
    : daemons_(daemons), state_(state), upload_dir_(std::move(upload_dir)) {}

void OtaControl::send_command(const std::string& method, json params, HttpResponse response) {
    daemons_.ota.call(method, std::move(params), [response](const DaemonLink::Result& result) mutable {
        if (result.ok()) response.json(200, json::object());
        else if (result.code == "invalid_params") response.error(400, "bad_request");
        else WebFormat::send_daemon_error(response, result);
    });
}

// otad luôn giữ manifest mới nhất khi đang nối broker, nên chỉ cần đọc manifest kèm trạng thái MQTT.
void OtaControl::check(HttpResponse response) {
    const json params = {{"sections", {"manifest", "mqtt"}}};

    daemons_.ota.call("get_state", params, [response](const DaemonLink::Result& result) mutable {
        const char* outcome = "failed";
        const json mqtt = result.ok() ? result.result.value("mqtt", json()) : json();
        if (mqtt.is_object() && mqtt.value("state", json()) == "connected") {
            outcome = result.result.value("manifest", json()).is_null() ? "latest" : "available";
        }

        response.json(200, {
            {"result", outcome},
            {"at", wall_ms()}
        });
    });
}

// Body rỗng thì cài theo manifest otad đang giữ, có url thì tải từ url đó.
void OtaControl::install(const HttpRequest& req, HttpResponse response) {
    const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (!body.is_object()) return response.error(400, "bad_request");

    json params = json::object();
    if (body.contains("url")) {
        if (!body["url"].is_string()) return response.error(400, "bad_request");
        params["url"] = body["url"];
    }

    send_command("install", std::move(params), std::move(response));
}

void OtaControl::reboot(HttpResponse response) {
    send_command("reboot", json::object(), std::move(response));
}

void OtaControl::dismiss_rollback(HttpResponse response) {
    send_command("dismiss_rollback", json::object(), std::move(response));
}

// Khởi động lại thiết bị qua powerd, trừ khi đang tải hoặc cài firmware.
void OtaControl::restart_device(HttpResponse response) {
    const std::string ota_state = state_.ota_state();
    if (ota_state == "downloading" || ota_state == "installing") return response.error(409, "busy");

    SN_LOG_NOTICE("api", "restart requested from web");
    daemons_.power.call("reboot", json::object(), [response](const DaemonLink::Result& result) mutable {
        if (result.ok()) response.json(200, json::object());
        else if (result.code == "reboot_failed") response.error(500, "reboot_failed");
        else WebFormat::send_daemon_error(response, result);
    }, kRestartWait);
}

/**
 * Kiểm tra trước khi trình duyệt gửi cả file, rồi ghi body thẳng xuống upload_dir_/upload.swu.
 * Nhận đủ thì đọc version trong sw-description và nhờ otad cài file đó.
 */
std::unique_ptr<UploadSink> OtaControl::open_upload(const HttpRequest& req, HttpResponse& response) {
    const std::string ota_state = state_.ota_state();
    if (!daemons_.ota.up()) {
        response.error(503, "daemon_unavailable");
        return nullptr;
    }

    const bool ota_busy = ota_state == "downloading" || ota_state == "installing" ||
                          ota_state == "done" || ota_state == "rebooting";
    if (uploading_ || ota_busy) {
        response.error(409, "busy");
        return nullptr;
    }

    if (req.content_length <= 0 || req.content_length > kMaxUpload) {
        response.error(400, "invalid_file");
        return nullptr;
    }

    struct statvfs fs{};
    if (::statvfs(upload_dir_.c_str(), &fs) == 0) {
        const std::int64_t free_bytes = static_cast<std::int64_t>(fs.f_bavail) * static_cast<std::int64_t>(fs.f_frsize);
        if (free_bytes < req.content_length + kUploadReserve) {
            response.error(507, "no_space");
            return nullptr;
        }
    }

    auto file = std::make_shared<UploadFile>();
    file->path     = upload_dir_ + "/upload.swu";
    file->expected = req.content_length;
    file->fd       = ::open(file->path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    if (file->fd < 0) {
        SN_LOG_ERR("api", "cannot create upload file: %s path=%s", log::errstr(errno).c_str(), file->path.c_str());
        response.error(500, "upload_failed");
        return nullptr;
    }

    SN_LOG_NOTICE("api", "upload started size=%lld", static_cast<long long>(file->expected));
    uploading_ = true;

    auto sink = std::make_unique<UploadSink>();

    sink->write = [file](const char* data, std::size_t size) {
        if (file->head.size() < kSwuHead) file->head.append(data, std::min(size, kSwuHead - file->head.size()));

        while (size > 0) {
            const ssize_t written = ::write(file->fd, data, size);
            if (written < 0) {
                if (errno == EINTR) continue;
                SN_LOG_ERR("api", "upload write failed: %s", log::errstr(errno).c_str());
                return false;
            }
            data += written;
            size -= static_cast<std::size_t>(written);
            file->size += written;
        }

        return true;
    };

    sink->abort = [this, file]() {
        SN_LOG_WARN("api", "upload aborted received=%lld", static_cast<long long>(file->size));
        file->discard();
        uploading_ = false;
    };

    sink->finish = [this, file](HttpResponse upload_response) {
        uploading_ = false;

        if (file->size != file->expected || ::fsync(file->fd) != 0) {
            file->discard();
            return upload_response.error(400, "invalid_file");
        }
        ::close(file->fd);
        file->fd = -1;

        const std::string version = swu_version(file->head);
        if (version.empty()) {
            file->discard();
            return upload_response.error(400, "invalid_file");
        }
        SN_LOG_NOTICE("api", "upload finished size=%lld version=%s", static_cast<long long>(file->size),
                      version.c_str());

        json params = {{"file", file->path}};
        if (valid_version(version)) params["version"] = version;

        daemons_.ota.call("install", std::move(params), [file, upload_response](const DaemonLink::Result& result) mutable {
            if (result.ok()) return upload_response.json(200, json::object());

            file->discard();
            if (result.code == "invalid_params") upload_response.error(400, "invalid_file");
            else WebFormat::send_daemon_error(upload_response, result);
        });
    };

    return sink;
}

/* Đọc version firmware từ phần đầu của file .swu được upload.
 *
 * File .swu là một archive cpio định dạng"newc". Entry đầu tiên bắt buộc
 * phải là sw_description, file này là file mô tả chứa version firmware.
 *
 * Mỗi entry cpio newc bắt đầu bằng header 110 byte ASCII:
 *
 *      offset  độ dài  trường
 *      0       6       magic 070701
 *      6       8       ino
 *      14      8       mode
 *      ...
 *      54      8       filesize      <- kích thước dữ liệu
 *      ...
 *      94      8       namesize
 *      102     8       check
 *      110     ...     tên file (padding tới bội số của 4)
 *              ...     dữ liệu file
 */
std::string OtaControl::swu_version(const std::string& head) {
    if (head.size() < 110 || head.compare(0, 6, "070701") != 0) return {}; // không phải cpio newc

    const auto hex_field = [&](std::size_t offset) {
        return std::strtoul(head.substr(offset, 8).c_str(), nullptr, 16);
    };

    const std::size_t size = hex_field(54), namesize = hex_field(94);
    if (namesize < 1 || head.compare(110, namesize - 1, "sw-description") != 0) return {};
    const std::size_t data_offset = (110 + namesize + 3) / 4 * 4;

    if (data_offset >= head.size()) return {};
    const std::string description = head.substr(data_offset, size);

    const auto key = description.find("version");
    if (key == std::string::npos) return "?";   // không tìm thấy
    const auto open_quote  = description.find('"', key);
    const auto close_quote = open_quote == std::string::npos ? open_quote : description.find('"', open_quote + 1);
    if (close_quote == std::string::npos) return "?";
    return description.substr(open_quote + 1, close_quote - open_quote - 1);
}

// Kiểm tra version có hợp lệ không trước khi gửi cho otad.
bool OtaControl::valid_version(const std::string& version) {
    if (version.empty() || version.size() > 64) return false;
    if (!std::isdigit(static_cast<unsigned char>(version.front()))) return false;
    return std::all_of(version.begin(), version.end(),
                       [](unsigned char ch) { return std::isalnum(ch) || std::strchr(".+_~-", ch); });
}

} // namespace sensornode::web
