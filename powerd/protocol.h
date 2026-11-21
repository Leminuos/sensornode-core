#pragma once

#include "powerd/error.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace sensornode::power {

std::string make_hello();

std::optional<std::string> handle_command(const std::string& line, nlohmann::json& pending);

std::string make_reboot_reply(nlohmann::json pending, PowerError err);

} // namespace sensornode::power
