#pragma once

#include "webd/ipc/daemon_client.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <utility>

namespace sensornode::web {

/**
 * Nói chuyện với settingsd và giữ các thông số của nó.
 * Giữ key và giá trị như settingsd, chỉ đổi sang tên của web trong to_web().
 */
class SettingsModel {
public:
    using ReplyHandler  = DaemonClient::ReplyHandler;
    using ChangeHandler = std::function<void(const std::string& event, const nlohmann::json& data)>;
    using ReloadHandler = std::function<void()>;

    SettingsModel();

    SettingsModel(const SettingsModel&) = delete;
    SettingsModel& operator=(const SettingsModel&) = delete;

    void on_change(ChangeHandler handler) { on_change_ = std::move(handler); }  // một phần trạng thái đổi
    void on_reload(ReloadHandler handler) { on_reload_ = std::move(handler); }  // vừa đọc lại toàn bộ hoặc mất kết nối
    void start() { client_.start(); }

    void set_many(const nlohmann::json& values, ReplyHandler on_reply);  // key và giá trị theo settingsd
    void reset(ReplyHandler on_reply);

    nlohmann::json value(const std::string& key) const;
    nlohmann::json to_web() const;

    /**
     * Đổi key và giá trị từ web sang settingsd: core_key trả nullptr khi key không có trong bảng,
     * core_value trả null khi giá trị dim sai. Các giá trị khác để settingsd kiểm tra.
     */
    static const char*    core_key(const std::string& web_key);
    static nlohmann::json core_value(const std::string& web_key, const nlohmann::json& value);

private:
    void load_state();
    void on_event(const std::string& event, const nlohmann::json& data);

    DaemonClient   client_;
    ChangeHandler  on_change_;
    ReloadHandler  on_reload_;
    nlohmann::json values_ = nullptr;  // null khi chưa đọc được từ settingsd
};

} // namespace sensornode::web
