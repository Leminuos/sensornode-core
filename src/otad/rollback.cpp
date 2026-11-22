#include "otad/rollback.h"

#include "common/core/atomic_file.h"
#include "common/core/log.h"

#include <filesystem>
#include <fstream>
#include <system_error>

namespace sensornode::ota {

void RollbackMarker::record(const std::string& version) {
    if (path_.empty() || version.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path_).parent_path(), ec);
    if (const int rc = write_file_atomic(path_, version + "\n")) {
        SN_LOG_ERR("ota", "cannot record pending version: %s path=%s", log::errstr(rc).c_str(), path_.c_str());
    }
}

std::string RollbackMarker::check(const SystemStatus& status) {
    if (path_.empty()) return {};

    std::string pending;
    std::ifstream(path_) >> pending;
    if (pending.empty()) return {};

    // Đang chờ reboot hoặc đang boot thử: chưa biết kết quả.
    if (!status.ustate || *status.ustate != 0 || !status.sw_version) return {};

    if (*status.sw_version == pending) {
        SN_LOG_INFO("ota", "update committed version=%s", pending.c_str());
        clear();
        return {};
    }
    SN_LOG_WARN("ota", "update rolled back version=%s running=%s", pending.c_str(), status.sw_version->c_str());
    return pending;
}

void RollbackMarker::clear() {
    if (path_.empty()) return;

    std::error_code ec;
    std::filesystem::remove(path_, ec);
    if (ec) SN_LOG_ERR("ota", "cannot remove pending version: %s path=%s", ec.message().c_str(), path_.c_str());
}

} // namespace sensornode::ota
