#include "otad/ota_manager.h"

#include "common/core/atomic_file.h"
#include "common/core/log.h"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

namespace sensornode::ota {

const char* state_name(OtaState state) {
    switch (state) {
    case OtaState::idle:            return "idle";
    case OtaState::downloading:     return "downloading";
    case OtaState::download_failed: return "download_failed";
    case OtaState::installing:      return "installing";
    case OtaState::install_failed:  return "install_failed";
    case OtaState::installed:       return "installed";
    case OtaState::rebooting:       return "rebooting";
    }
    return "unknown";
}

namespace {

const std::vector<std::string> kRebootCmd = {"systemctl", "reboot"};

constexpr std::size_t kMaxManifestSize = 4096;
constexpr std::size_t kMaxVersionLen   = 64;
constexpr std::size_t kMaxUrlLen       = 1024;

/**
 * 1 đến 64 ký tự [0-9A-Za-z.+_~-], bắt đầu bằng chữ số.
 */
bool is_valid_version(const std::string& version) {
    if (version.empty() || version.size() > kMaxVersionLen) return false;
    if (!std::isdigit(static_cast<unsigned char>(version.front()))) return false;
    return std::all_of(version.begin(), version.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '.' || ch == '+' || ch == '_' || ch == '~' || ch == '-';
    });
}

/**
 * http(s) url không có khoảng trắng và ký tự điều khiển.
 */
bool is_valid_url(const std::string& url) {
    if (url.empty() || url.size() > kMaxUrlLen) return false;
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;
    return std::none_of(url.begin(), url.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; });
}

} // namespace

/**
 * Đọc trạng thái A/B lúc khởi động. Đã cài xong mà chưa reboot thì bắt đầu ở installed.
 */
OtaManager::OtaManager(bool fake_installer, std::string pending_path)
    : pending_path_(std::move(pending_path)) {
    boot_ = SystemInfo::read();

    if (fake_installer) {
        SN_LOG_INFO("ota", "installer=fake");
        installer_ = make_fake_installer();
    }
    else {
        SN_LOG_INFO("ota", "installer=swupdate tool=%s progress=%s", kSwupdateTool, kProgressSocket);
        installer_ = make_swupdate_installer();
    }

    if (boot_.reboot_pending()) state_ = OtaState::installed;

    rolled_back_ = check_rollback();

    installer_->on_event([this](const Event& event) { dispatch(event); });
    
    reboot_.on_output([](const std::string& line) {
        SN_LOG_INFO("reboot", "%s", line.c_str());
    });

    reboot_.on_exit([this](const Process::ExitStatus& status) {
        SN_LOG_INFO("reboot", "command finished: %s", status.describe().c_str());
        if (status.success()) return;
        dispatch({EventType::reboot_failed});
    });
}

OtaError OtaManager::dispatch(const Event& event) {
    const OtaState state = state_;
    const bool working = state == OtaState::downloading || state == OtaState::installing;

    switch (event.type) {
    case EventType::install:
        if (state == OtaState::idle || state == OtaState::download_failed || state == OtaState::install_failed) {
            const std::string& url = event.url;
            const bool from_file = !url.empty() && url.front() == '/';
            if (url.empty() && manifest_.version.empty()) return OtaError::no_update;
            
            const std::string target = url.empty() ? manifest_.url : url;
            if (!from_file && !is_valid_url(target)) return OtaError::invalid_url;
            
            if (SystemInfo::read().trial_boot()) return OtaError::trial_boot;

            std::string version;
            if (from_file) version = file_version_;
            else if (target == manifest_.url) version = manifest_.version;

            error_.clear();
            percent_  = 0;
            install_url_     = target;
            install_source_  = from_file ? "file" : "server";
            install_version_ = version;
            SN_LOG_NOTICE("ota", "install started url=%s", log::quote(target).c_str());

            change_state(from_file ? OtaState::installing : OtaState::downloading);

            if (!installer_->start(target)) {
                SN_LOG_ERR("ota", "cannot start installer");
                dispatch({EventType::install_failed, 0, {}, "start_failed"});
            }
            return OtaError::none;
        }
        if (working) return OtaError::busy;
        return OtaError::reboot_pending;    // installed, rebooting

    case EventType::reboot:
        if (state == OtaState::installed) {
            error_.clear();
            SN_LOG_NOTICE("ota", "reboot requested");
            change_state(OtaState::rebooting);

            try {
                reboot_.start(kRebootCmd);
            } catch (const std::exception& e) {
                SN_LOG_ERR("reboot", "spawn failed: %s", e.what());
                dispatch({EventType::reboot_failed});
                return OtaError::none;
            }
            SN_LOG_NOTICE("reboot", "spawned pid=%d", static_cast<int>(reboot_.pid()));
            return OtaError::none;
        }
        if (state == OtaState::rebooting) return OtaError::already_rebooting;
        if (working) return OtaError::busy;
        return OtaError::nothing_installed;   // idle, download_failed, install_failed

    case EventType::download_progress:
        if (state == OtaState::downloading) update_percent(event.percent);
        break;

    case EventType::install_progress:
        if (state == OtaState::downloading) {
            percent_ = std::clamp(event.percent, 0, 100);
            change_state(OtaState::installing);
        }
        else if (state == OtaState::installing) {
            update_percent(event.percent);
        }
        break;

    case EventType::install_ok:
        if (working) {
            SN_LOG_NOTICE("ota", "install succeeded url=%s", log::quote(install_url_).c_str());
            record_pending_version(install_version_);
            remove_uploaded();
            change_state(OtaState::installed);

            if (!manifest_.version.empty() && manifest_.url == install_url_) clear_manifest();
        }
        break;

    case EventType::install_failed:
        if (working) fail_install(event);
        break;

    case EventType::reboot_failed:
        if (state == OtaState::rebooting) {
            error_ = "reboot_failed";
            change_state(OtaState::installed);
        }
        break;
    }

    return OtaError::none;
}

void OtaManager::fail_install(const Event& event) {
    error_ = event.error.empty() ? "unknown" : event.error;

    const bool download_error = (error_ == "network_error") || (error_ == "http_error") ||
                                ((error_ == "unknown") && (state_ == OtaState::downloading));

    SN_LOG_ERR("ota", "install failed error=%s url=%s", error_.c_str(), log::quote(install_url_).c_str());
    remove_uploaded();
    change_state(download_error ? OtaState::download_failed : OtaState::install_failed);
}

OtaError OtaManager::install_file(const std::string& path, const std::string& version) {
    const std::string prefix = upload_dir_ + "/";
    struct stat sb{};

    if (upload_dir_.empty() || path.rfind(prefix, 0) != 0 || path.find("..") != std::string::npos ||
        path.find('/', prefix.size()) != std::string::npos || ::stat(path.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode)) {
        SN_LOG_WARN("ota", "install file rejected path=%s", log::quote(path).c_str());
        return OtaError::invalid_file;
    }
    
    if (!version.empty() && !is_valid_version(version)) {
        SN_LOG_WARN("ota", "install file rejected version=%s", log::quote(version).c_str());
        return OtaError::invalid_file;
    }

    file_version_ = version;
    const OtaError err = dispatch({EventType::install, 0, path});
    file_version_.clear();
    return err;
}

void OtaManager::remove_uploaded() {
    if (install_source_ != "file") return;
    if (::unlink(install_url_.c_str()) != 0) {
        SN_LOG_WARN("ota", "remove uploaded file failed: %s path=%s", log::errstr(errno).c_str(), install_url_.c_str());
    }
}

void OtaManager::dismiss_rollback() {
    if (rolled_back_.empty()) return;

    clear_pending_version();
    rolled_back_.clear();
    if (on_rollback_changed_) on_rollback_changed_();
}

void OtaManager::record_pending_version(const std::string& version) {
    if (pending_path_.empty() || version.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(pending_path_).parent_path(), ec);
    if (const int rc = write_file_atomic(pending_path_, version + "\n")) {
        SN_LOG_ERR("ota", "cannot record pending version: %s path=%s", log::errstr(rc).c_str(), pending_path_.c_str());
    }
}

/**
 * Gọi lúc khởi động. Trả về version bị rollback, file giữ tới khi dismiss_rollback.
 */
std::string OtaManager::check_rollback() {
    if (pending_path_.empty()) return {};

    std::string pending;
    std::ifstream(pending_path_) >> pending;
    if (pending.empty()) return {};

    // Đang chờ reboot hoặc đang boot thử: chưa biết kết quả.
    if (boot_.ustate != 0 || boot_.sw_version.empty()) return {};

    if (boot_.sw_version == pending) {
        SN_LOG_INFO("ota", "update committed version=%s", pending.c_str());
        clear_pending_version();
        return {};
    }

    SN_LOG_WARN("ota", "update rolled back version=%s running=%s", pending.c_str(), boot_.sw_version.c_str());
    return pending;
}

void OtaManager::clear_pending_version() {
    if (pending_path_.empty()) return;

    std::error_code ec;
    std::filesystem::remove(pending_path_, ec);
    if (ec) {
        SN_LOG_ERR("ota", "cannot remove pending version: %s path=%s", ec.message().c_str(), pending_path_.c_str());
    }
}

void OtaManager::change_state(OtaState state) {
    state_ = state;
    SN_LOG_INFO("ota", "state=%s", state_name(state));
    notify_ota();
}

void OtaManager::update_percent(int percent) {
    percent = std::clamp(percent, 0, 100);
    if (percent == percent_) return;

    percent_ = percent;
    notify_ota();
}

/**
 * Tách version thành các số theo dấu chấm, mỗi cụm chỉ lấy các chữ số ở đầu: "0.10.2-rc1" -> {0, 10, 2}.
 */
std::vector<std::uint64_t> OtaManager::parse_version(const std::string& version) {
    std::vector<std::uint64_t> numbers;
    std::uint64_t number = 0;
    bool in_digits = true;

    for (const char c : version) {
        if (c == '.') {
            numbers.push_back(number);
            number = 0;
            in_digits = true;
        } 
        else if (in_digits && std::isdigit(static_cast<unsigned char>(c))) {
            number = std::min<std::uint64_t>(number * 10 + static_cast<std::uint64_t>(c - '0'), 1'000'000'000);
        }
        else {
            in_digits = false;
        }
    }
    numbers.push_back(number);
    return numbers;
}

/**
 * So với sw_version đang chạy từng số từ trái sang, cụm thiếu tính là 0: "0.10.0" mới hơn "0.9.1".
 */
bool OtaManager::is_new_version_available(const std::string& manifest_version) const {
    const auto manifest_numbers = parse_version(manifest_version);
    const auto running_numbers  = parse_version(boot_.sw_version);
    const std::size_t count = std::max(manifest_numbers.size(), running_numbers.size());

    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t manifest_number = i < manifest_numbers.size() ? manifest_numbers[i] : 0;
        const std::uint64_t running_number  = i < running_numbers.size()  ? running_numbers[i]  : 0;
        if (manifest_number != running_number) return manifest_number > running_number;
    }
    return false;
}

/**
 * Giữ payload vào new_manifest_ khi nó là manifest hợp lệ và mới hơn bản đang chạy.
 * Với --force-update thì mọi manifest hợp lệ đều được nhận.
 */
void OtaManager::check_new_manifest(std::string_view payload) {
    using nlohmann::json;

    new_manifest_ = {};

    if (payload.size() > kMaxManifestSize) {
        SN_LOG_WARN("ota", "manifest rejected: payload too large size=%zu", payload.size());
        return;
    }

    const json j = json::parse(payload, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        SN_LOG_WARN("ota", "manifest rejected: invalid json");
        return;
    }

    Manifest manifest;

    const auto version = j.find("version");
    if (version == j.end() || !version->is_string() || !is_valid_version(version->get<std::string>())) {
        SN_LOG_WARN("ota", "manifest rejected: invalid version");
        return;
    }
    manifest.version = version->get<std::string>();

    const auto url = j.find("url");
    if (url == j.end() || !url->is_string() || !is_valid_url(url->get<std::string>())) {
        SN_LOG_WARN("ota", "manifest rejected: invalid url");
        return;
    }
    manifest.url = url->get<std::string>();

    const auto size = j.find("size");
    if (size != j.end()) {
        if (!size->is_number_unsigned()) {
            SN_LOG_WARN("ota", "manifest rejected: invalid size");
            return;
        }
        manifest.size = size->get<std::uint64_t>();
    }

    const auto sha256 = j.find("sha256");
    if (sha256 != j.end()) {
        if (!sha256->is_string() || sha256->get_ref<const std::string&>().size() != 64 ||
            !std::all_of(sha256->get_ref<const std::string&>().begin(), sha256->get_ref<const std::string&>().end(),
                         [](unsigned char c) { return std::isxdigit(c); })) {
            SN_LOG_WARN("ota", "manifest rejected: invalid sha256");
            return;
        }
        manifest.sha256 = sha256->get<std::string>();
        std::transform(manifest.sha256.begin(), manifest.sha256.end(), manifest.sha256.begin(),
                       [](unsigned char c) { return std::tolower(c); });
    }

    // --force-update: nhận mọi manifest hợp lệ, không so version.
    if (force_update_) {
        SN_LOG_INFO("ota", "manifest accepted (force-update) version=%s", manifest.version.c_str());
        new_manifest_ = std::move(manifest);
        return;
    }

    if (boot_.sw_version.empty()) {
        SN_LOG_WARN("ota", "manifest ignored: running version unknown version=%s", manifest.version.c_str());
        return;
    }

    if (!is_new_version_available(manifest.version)) {
        SN_LOG_INFO("ota", "manifest not newer version=%s", manifest.version.c_str());
        return;
    }

    new_manifest_ = std::move(manifest);
}

void OtaManager::set_manifest() {
    if (!has_new_manifest()) return;

    Manifest manifest = std::move(new_manifest_);
    new_manifest_ = {};
    if (manifest == manifest_) return;

    manifest_ = std::move(manifest);
    if (on_manifest_changed_) on_manifest_changed_();
}

void OtaManager::clear_manifest() {
    if (manifest_.version.empty()) return;

    manifest_ = {};
    SN_LOG_INFO("ota", "no update available");
    if (on_manifest_changed_) on_manifest_changed_();
}

} // namespace sensornode::ota
