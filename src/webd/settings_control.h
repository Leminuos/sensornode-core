#pragma once

#include "webd/daemon_link.h"
#include "webd/http_server.h"
#include "webd/web_state.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sensornode::web {

// Đổi settings từ web: PUT /api/settings, POST /api/settings/reset, PUT /api/mqtt.
class SettingsControl {
public:
    SettingsControl(Daemons& daemons, WebState& state);

    SettingsControl(const SettingsControl&) = delete;
    SettingsControl& operator=(const SettingsControl&) = delete;

    void update(const HttpRequest& req, HttpResponse response);
    void reset(HttpResponse response);
    void set_broker(const HttpRequest& req, HttpResponse response);

private:
    // Các key cần ghi vào settingsd, ghi lần lượt từng key một.
    struct UpdateJob {
        std::vector<std::pair<std::string, nlohmann::json>> values;     // key theo tên của settingsd
        std::size_t  next = 0;
        HttpResponse response;
    };

    void set_interval(std::shared_ptr<UpdateJob> job, std::int64_t interval_s);
    void apply_next(std::shared_ptr<UpdateJob> job);

    Daemons&  daemons_;
    WebState& state_;
};

} // namespace sensornode::web
