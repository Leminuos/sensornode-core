#pragma once

#include "otad/install/installer.h"
#include "otad/ota_types.h"
#include "otad/rebooter.h"
#include "otad/rollback.h"
#include "otad/system_info.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace sensornode::ota {

class OtaManager {
public:
    using ChangeHandler = std::function<void(OtaChange, const Snapshot&)>;

    OtaManager(std::unique_ptr<Installer> installer, std::unique_ptr<Rebooter> rebooter,
               const SystemInfo& sys, const SystemStatus& status, std::string pending_path = {});

    OtaManager(const OtaManager&) = delete;
    OtaManager& operator=(const OtaManager&) = delete;

    // url rỗng thì cài bản available. OtaError::none nghĩa là đã nhận lệnh, kết quả báo qua on_change.
    OtaError install(const std::string& url) { return dispatch({EventType::install, 0, url}); }

    // Cài file client đã tải lên upload_dir. otad xoá file khi cài xong hoặc lỗi.
    OtaError install_file(const std::string& path, const std::string& version);
    void  set_upload_dir(std::string dir) { upload_dir_ = std::move(dir); }

    // Chỉ nhận ở done.
    OtaError reboot() { return dispatch({EventType::reboot}); }

    void dismiss_rollback();

    // Manifest mới nhận, nullopt khi manifest bị xoá; chỉ giữ nếu mới hơn bản đang chạy.
    void offer(std::optional<Manifest> manifest);

    void set_force_update(bool force) noexcept { force_update_ = force; }

    const Snapshot& snapshot() const noexcept { return snap_; }

    void on_change(ChangeHandler handler) { on_change_ = std::move(handler); }

private:
    OtaError dispatch(const Event& event);

    // Mỗi state một handler, xem bảng ở đầu ota_manager.cpp.
    OtaError on_idle(const Event& event);
    OtaError on_downloading(const Event& event);
    OtaError on_installing(const Event& event);
    OtaError on_done(const Event& event);
    OtaError on_failed(const Event& event);
    OtaError on_rebooting(const Event& event);

    OtaError begin_install(const std::string& url);
    void  begin_reboot();
    void  finish_install();
    void  fail_install(const std::string& error);
    void  remove_uploaded();
    void  fail_reboot(const std::string& error);

    void enter(OtaState state);
    void update_percent(int percent);
    void set_available(std::optional<Manifest> manifest);
    void notify(OtaChange change);

    std::unique_ptr<Installer> installer_;
    std::unique_ptr<Rebooter>  rebooter_;
    RollbackMarker             marker_;
    const SystemInfo&          sys_;
    std::optional<std::string> running_version_;
    bool                       force_update_ = false;
    std::string                upload_dir_;
    std::string                file_version_;   // version của install_file đang chờ begin_install
    Snapshot                   snap_;
    ChangeHandler              on_change_;
};

} // namespace sensornode::ota
