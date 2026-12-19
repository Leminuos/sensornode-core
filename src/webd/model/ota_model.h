#pragma once

#include "webd/ipc/daemon_client.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace sensornode::web {

class OtaModel {
public:
    using ReplyHandler  = DaemonClient::ReplyHandler;
    using ChangeHandler = std::function<void(const std::string& event, const nlohmann::json& data)>;
    using ReloadHandler = std::function<void()>;

    OtaModel();

    OtaModel(const OtaModel&) = delete;
    OtaModel& operator=(const OtaModel&) = delete;

    void on_change(ChangeHandler handler) { on_change_ = std::move(handler); }  // một phần trạng thái đổi
    void on_reload(ReloadHandler handler) { on_reload_ = std::move(handler); }  // vừa đọc lại toàn bộ hoặc mất kết nối
    void start() { client_.start(); }
    bool ready() const noexcept { return client_.ready(); }

    void check(ReplyHandler on_reply);

    void install(const std::optional<std::string>& url, ReplyHandler on_reply);
    void install_file(const std::string& path, const std::string& version, ReplyHandler on_reply);

    void reboot(ReplyHandler on_reply);
    void dismiss_rollback(ReplyHandler on_reply);

    const nlohmann::json& system() const noexcept { return system_; }

    std::string web_state() const;
    nlohmann::json web_ota() const;
    nlohmann::json web_rollback() const;
    nlohmann::json web_event() const;

private:
    void load_state();
    void refresh_system();
    void on_event(const std::string& event, const nlohmann::json& data);

    DaemonClient   client_;
    ChangeHandler  on_change_;
    ReloadHandler  on_reload_;
    bool           loaded_   = false;    // false thì web_ota() là null
    nlohmann::json ota_      = nullptr;  // section ota
    nlohmann::json manifest_ = nullptr;  // section manifest
    nlohmann::json rollback_ = nullptr;  // section rollback
    nlohmann::json system_   = nullptr;  // section system
};

} // namespace sensornode::web
