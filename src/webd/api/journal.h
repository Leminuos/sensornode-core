#pragma once

#include "common/core/process.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sensornode::web {

/**
 * Đọc log cảnh báo của telemetryd và otad bằng journalctl.
 * Các request đến trong lúc journalctl đang chạy dùng chung kết quả của lần chạy đó.
 */
class Journal {
public:
    using ResultHandler = std::function<void(bool ok, nlohmann::json entries)>;

    static bool valid_source(const std::string& source);  // all, sensor, mqtt hoặc ota

    void read(const std::string& source, ResultHandler on_result);

private:
    void start();
    void finish(bool ok);

    std::unique_ptr<Process>    process_;
    std::vector<nlohmann::json> entries_;  // mới nhất trước
    std::vector<std::pair<std::string, ResultHandler>> waiters_;
};

} // namespace sensornode::web
