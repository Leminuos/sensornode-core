#pragma once

#include "otad/ota_types.h"
#include "otad/system_info.h"

#include <nlohmann/json.hpp>

#include <string>

namespace sensornode::ota {

enum class CommandType { invalid, ping, status, install, reboot, dismiss_rollback, check };

struct Command {
    CommandType    type  = CommandType::invalid;
    OtaError       error = OtaError::none;
    std::string    url;
    std::string    file;       // install từ file đã tải lên thiết bị
    std::string    version;    // version của file, client tự đọc từ sw-description
    nlohmann::json reply;
};

Command parse_command(const std::string& line);

std::string make_reply(const Command& cmd, OtaError err);

std::string make_status_reply(const Command& cmd, const Snapshot& ota, const SystemStatus& sys);

std::string make_hello(const Snapshot& ota);

std::string make_event(OtaChange change, const Snapshot& ota);

// Reply của check: available là manifest otad đang giữ sau khi kiểm tra.
std::string make_check_reply(const Command& cmd, const Snapshot& ota, OtaError err);

// Broadcast khi trạng thái A/B đổi, ví dụ bản chạy thử vừa được commit.
std::string make_system_event(const SystemStatus& sys);

} // namespace sensornode::ota
