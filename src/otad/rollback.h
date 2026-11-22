#pragma once

#include "otad/system_info.h"

#include <string>

namespace sensornode::ota {

// U-Boot rollback chỉ đặt lại ustate=0 nên otad tự ghi version đang thử ra file để boot sau
// biết bản đó có được commit không. Path rỗng thì tắt.
class RollbackMarker {
public:
    explicit RollbackMarker(std::string path) : path_(std::move(path)) {}

    void record(const std::string& version);

    // Gọi lúc khởi động. Trả về version bị rollback, marker giữ tới khi clear().
    std::string check(const SystemStatus& status);

    void clear();

private:
    std::string path_;
};

} // namespace sensornode::ota
