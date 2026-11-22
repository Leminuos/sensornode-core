/*
 * Máy trạng thái OTA
 * ==================
 *
 *   +------+  install   +-------------+  install_progress  +------------+  install_ok  +------+
 *   | idle | ---------> | downloading | -----------------> | installing | -----------> | done |
 *   +------+            +-------------+                    +------------+              +------+
 *                          ^     |                               |                        |  ^
 *                          |     | install_failed                | install_failed  reboot |  | reboot_failed
 *                  install |     v                               |                        v  |
 *                          | +--------+                          |                   +-----------+
 *                          +-| failed | <------------------------+                   | rebooting |
 *                            +--------+                                              +-----------+
 */

#include "otad/ota_manager.h"

#include "common/core/log.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

namespace sensornode::ota {

const char* state_name(OtaState state) {
    switch (state) {
    case OtaState::idle:        return "idle";
    case OtaState::downloading: return "downloading";
    case OtaState::installing:  return "installing";
    case OtaState::done:        return "done";
    case OtaState::failed:      return "failed";
    case OtaState::rebooting:   return "rebooting";
    }
    return "unknown";
}

OtaManager::OtaManager(std::unique_ptr<Installer> installer, std::unique_ptr<Rebooter> rebooter,
                       const SystemInfo& sys, const SystemStatus& status, std::string pending_path)
    : installer_(std::move(installer)),
      rebooter_(std::move(rebooter)),
      marker_(std::move(pending_path)),
      sys_(sys),
      running_version_(status.sw_version) {
    if (status.reboot_pending()) {
        snap_.state   = OtaState::done;
        snap_.percent = 100;
    }
    snap_.rolled_back = marker_.check(status);

    installer_->on_event([this](const Event& event) { dispatch(event); });
    rebooter_->on_event([this](const Event& event) { dispatch(event); });
}

OtaError OtaManager::dispatch(const Event& event) {
    switch (snap_.state) {
    case OtaState::idle:        return on_idle(event);
    case OtaState::downloading: return on_downloading(event);
    case OtaState::installing:  return on_installing(event);
    case OtaState::done:        return on_done(event);
    case OtaState::failed:      return on_failed(event);
    case OtaState::rebooting:   return on_rebooting(event);
    }
    return OtaError::none;
}

OtaError OtaManager::on_idle(const Event& event) {
    switch (event.type) {
    case EventType::install: return begin_install(event.text);
    case EventType::reboot:  return OtaError::no_update_installed;
    case EventType::download_progress:
    case EventType::install_progress:
    case EventType::install_ok:
    case EventType::install_failed:
    case EventType::reboot_failed:
        break;
    }
    return OtaError::none;
}

OtaError OtaManager::on_downloading(const Event& event) {
    switch (event.type) {
    case EventType::install:
    case EventType::reboot:
        return OtaError::busy;
    case EventType::download_progress:
        update_percent(event.percent);
        break;
    case EventType::install_progress:
        snap_.percent = std::clamp(event.percent, 0, 100);
        enter(OtaState::installing);
        break;
    case EventType::install_ok:
        finish_install();
        break;
    case EventType::install_failed:
        fail_install(event.text);
        break;
    case EventType::reboot_failed:
        break;
    }
    return OtaError::none;
}

OtaError OtaManager::on_installing(const Event& event) {
    switch (event.type) {
    case EventType::install:
    case EventType::reboot:
        return OtaError::busy;
    case EventType::install_progress:
        update_percent(event.percent);
        break;
    case EventType::install_ok:
        finish_install();
        break;
    case EventType::install_failed:
        fail_install(event.text);
        break;
    case EventType::download_progress:
    case EventType::reboot_failed:
        break;
    }
    return OtaError::none;
}

OtaError OtaManager::on_done(const Event& event) {
    switch (event.type) {
    case EventType::install:
        return OtaError::reboot_pending;
    case EventType::reboot:
        begin_reboot();
        break;
    case EventType::download_progress:
    case EventType::install_progress:
    case EventType::install_ok:
    case EventType::install_failed:
    case EventType::reboot_failed:
        break;
    }
    return OtaError::none;
}

OtaError OtaManager::on_failed(const Event& event) {
    return on_idle(event);
}

OtaError OtaManager::on_rebooting(const Event& event) {
    switch (event.type) {
    case EventType::install:
        return OtaError::reboot_pending;
    case EventType::reboot:
        return OtaError::already_rebooting;
    case EventType::reboot_failed:
        fail_reboot(event.text);
        break;
    case EventType::download_progress:
    case EventType::install_progress:
    case EventType::install_ok:
    case EventType::install_failed:
        break;
    }
    return OtaError::none;
}

OtaError OtaManager::install_file(const std::string& path, const std::string& version) {
    const std::string prefix = upload_dir_ + "/";
    struct stat sb{};
    if (upload_dir_.empty() || path.rfind(prefix, 0) != 0 || path.find("..") != std::string::npos ||
        path.find('/', prefix.size()) != std::string::npos || ::stat(path.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode)) {
        SN_LOG_WARN("ota", "install file rejected path=%s", log::quote(path).c_str());
        return OtaError::invalid_file;
    }
    file_version_ = version;
    const OtaError err = dispatch({EventType::install, 0, path});
    file_version_.clear();
    return err;
}

OtaError OtaManager::begin_install(const std::string& url) {
    const bool file = !url.empty() && url.front() == '/';
    if (url.empty() && !snap_.available) return OtaError::no_update_available;
    const std::string target = url.empty() ? snap_.available->url : url;
    if (!file && !valid_url(target)) return OtaError::invalid_url;
    if (sys_.read().trial_boot()) return OtaError::trial_boot;

    snap_.url     = target;
    snap_.source  = file ? "file" : "server";
    snap_.version = file ? file_version_
                  : snap_.available && snap_.available->url == target ? snap_.available->version : std::string();
    snap_.error.clear();
    snap_.failed_in.clear();
    snap_.percent = 0;
    SN_LOG_NOTICE("ota", "install started url=%s", log::quote(target).c_str());
    enter(OtaState::downloading);

    if (!installer_->start(target)) fail_install(installer_->error());
    return OtaError::none;
}

void OtaManager::begin_reboot() {
    snap_.error.clear();
    SN_LOG_NOTICE("ota", "reboot requested");
    enter(OtaState::rebooting);

    if (!rebooter_->start()) fail_reboot(rebooter_->error());
}

void OtaManager::finish_install() {
    snap_.percent = 100;
    SN_LOG_NOTICE("ota", "install succeeded url=%s", log::quote(snap_.url).c_str());
    marker_.record(snap_.version);
    if (snap_.available && snap_.available->url == snap_.url) snap_.available.reset();
    remove_uploaded();
    enter(OtaState::done);
}

void OtaManager::remove_uploaded() {
    if (snap_.source != "file") return;
    if (::unlink(snap_.url.c_str()) != 0) {
        SN_LOG_WARN("ota", "remove uploaded file failed: %s path=%s", log::errstr(errno).c_str(), snap_.url.c_str());
    }
}

void OtaManager::dismiss_rollback() {
    if (snap_.rolled_back.empty()) return;

    marker_.clear();
    snap_.rolled_back.clear();
    notify(OtaChange::rollback);
}

void OtaManager::fail_install(const std::string& error) {
    snap_.error     = error.empty() ? "unknown error" : error;
    snap_.failed_in = snap_.state == OtaState::installing ? "install" : "download";
    SN_LOG_ERR("ota", "install failed in %s: %s url=%s", snap_.failed_in.c_str(), snap_.error.c_str(),
               log::quote(snap_.url).c_str());
    remove_uploaded();
    enter(OtaState::failed);
}

void OtaManager::fail_reboot(const std::string& error) {
    snap_.error = "reboot failed: " + error;
    SN_LOG_ERR("ota", "%s", snap_.error.c_str());
    enter(OtaState::done);
}

void OtaManager::enter(OtaState state) {
    snap_.state = state;
    SN_LOG_INFO("ota", "state=%s", state_name(state));
    notify(OtaChange::state);
}

// SWUpdate gửi progress rất dày, chỉ báo client khi phần trăm đổi.
void OtaManager::update_percent(int percent) {
    percent = std::clamp(percent, 0, 100);
    if (percent == snap_.percent) return;
    snap_.percent = percent;
    notify(OtaChange::progress);
}

void OtaManager::offer(std::optional<Manifest> manifest) {
    if (manifest && force_update_) {
        SN_LOG_INFO("ota", "manifest accepted (force-update) version=%s running=%s",
                    manifest->version.c_str(), running_version_ ? running_version_->c_str() : "?");
    } else if (manifest) {
        if (!running_version_) {
            SN_LOG_WARN("ota", "manifest ignored: running version unknown version=%s", manifest->version.c_str());
            manifest.reset();
        } else if (compare_versions(manifest->version, *running_version_) <= 0) {
            SN_LOG_INFO("ota", "manifest not newer version=%s running=%s",
                        manifest->version.c_str(), running_version_->c_str());
            manifest.reset();
        }
    }
    set_available(std::move(manifest));
}

void OtaManager::set_available(std::optional<Manifest> manifest) {
    if (manifest == snap_.available) return;
    snap_.available = std::move(manifest);
    if (snap_.available) {
        SN_LOG_NOTICE("ota", "update available version=%s url=%s", snap_.available->version.c_str(),
                      log::quote(snap_.available->url).c_str());
    } else {
        SN_LOG_INFO("ota", "no update available");
    }
    notify(OtaChange::available);
}

void OtaManager::notify(OtaChange change) {
    if (on_change_) on_change_(change, snap_);
}

} // namespace sensornode::ota
