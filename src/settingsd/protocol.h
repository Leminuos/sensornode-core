#pragma once

#include "settingsd/store.h"

#include <string>

namespace sensornode::settings {

// Message gửi ngay khi client kết nối
std::string make_hello(const Store& store);

std::string handle_command(const std::string& line, Store& store, std::string& event);

} // namespace sensornode::settings
