#pragma once

#include "common/core/timer.h"
#include "settingsd/error.h"

#include <nlohmann/json.hpp>

#include <string>

namespace sensornode::settings {

// Nguồn duy nhất của thông số người dùng đổi được. Khai báo key trong kSchema (store.cpp).
class Store {
public:
    explicit Store(std::string path);

    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    const nlohmann::json& values() const noexcept { return values_; }

    SettingsError set(const std::string& key, const nlohmann::json& value);

    /**
     * Kiểm tra mọi key trước, chỉ ghi khi tất cả hợp lệ: lỗi thì không key nào bị đổi.
     */
    SettingsError set_many(const nlohmann::json& values);

    bool reset();

    void flush();

private:
    static SettingsError check(const std::string& key, const nlohmann::json& value);
    void write(const std::string& key, const nlohmann::json& value);

    void load_defaults();
    void load();
    bool save();

    std::string    path_;
    nlohmann::json root_   = nlohmann::json::object();  // giữ cả key không biết
    nlohmann::json values_ = nlohmann::json::object();
    bool           dirty_  = false;
    Timer          save_timer_;
};

} // namespace sensornode::settings
