#pragma once

#include "common/core/process.h"
#include "otad/install/installer.h"
#include "otad/ota_types.h"
#include "otad/system_info.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sensornode::ota {

class OtaManager {
public:
    using ChangeHandler = std::function<void()>;

    explicit OtaManager(bool fake_installer, std::string pending_path = {});

    OtaManager(const OtaManager&) = delete;
    OtaManager& operator=(const OtaManager&) = delete;

    // url rỗng thì cài theo manifest đang giữ.
    OtaError install(const std::string& url) { return dispatch({EventType::install, 0, url}); }

    OtaError install_file(const std::string& path, const std::string& version);
    void  set_upload_dir(std::string dir) { upload_dir_ = std::move(dir); }

    OtaError reboot() { return dispatch({EventType::reboot}); }

    void dismiss_rollback();

    void check_new_manifest(std::string_view payload);
    bool has_new_manifest() const noexcept { return has_new_manifest_; }
    void set_manifest();
    void clear_manifest();

    void set_force_update(bool force) noexcept { force_update_ = force; }

    OtaState get_state() const noexcept { return state_; }
    int get_percent() const noexcept { return percent_; }

    const std::string& get_install_source() const noexcept { return install_source_; }
    const std::string& get_install_version() const noexcept { return install_version_; }
    const std::string& get_install_url() const noexcept { return install_url_; }

    const std::string& get_error() const noexcept { return error_; }

    const std::string& get_rolled_back() const noexcept { return rolled_back_; }

    const Manifest& get_manifest() const noexcept { return manifest_; }

    const SystemStatus& get_boot() const noexcept { return boot_; }

    // Gọi mỗi khi một field của section tương ứng đổi.
    void on_ota_changed(ChangeHandler handler)      { on_ota_changed_ = std::move(handler); }
    void on_manifest_changed(ChangeHandler handler) { on_manifest_changed_ = std::move(handler); }
    void on_rollback_changed(ChangeHandler handler) { on_rollback_changed_ = std::move(handler); }

private:
    OtaError dispatch(const Event& event);
    void fail_install(const Event& event);

    void remove_uploaded();

    void change_state(OtaState state);
    void update_percent(int percent);
    void notify_ota() { if (on_ota_changed_) on_ota_changed_(); }

    /**
     * U-Boot rollback chỉ đặt lại ustate=0 nên otad tự ghi version đang thử ra pending_path_
     * để lần boot sau biết bản đó có được commit không. pending_path_ rỗng thì tắt.
     */
    void record_pending_version(const std::string& version);
    std::string check_rollback();
    void clear_pending_version();

    static std::vector<std::uint64_t> parse_version(const std::string& version);
    bool is_new_version_available(const std::string& manifest_version) const;

    SystemStatus               boot_;
    std::unique_ptr<Installer> installer_;
    Process                    reboot_;
    std::string          pending_path_;
    bool                       force_update_ = false;
    std::string                upload_dir_;
    std::string                file_version_;   // version của install_file đang chờ dispatch
    Manifest                   new_manifest_;
    bool                       has_new_manifest_ = false;

    OtaState    state_   = OtaState::idle;
    int         percent_ = 0;
    std::string install_source_;
    std::string install_version_;
    std::string install_url_;
    std::string error_;     // mã lỗi của section ota, rỗng khi không có lỗi
    std::string rolled_back_;
    Manifest    manifest_;

    ChangeHandler on_ota_changed_;
    ChangeHandler on_manifest_changed_;
    ChangeHandler on_rollback_changed_;
};

} // namespace sensornode::ota
