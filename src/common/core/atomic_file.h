#pragma once

#include <string>
#include <string_view>

namespace sensornode {

// Ghi file tạm rồi rename để mất điện giữa chừng không làm hỏng file cũ.
// Trả về 0 nếu thành công, ngược lại trả về errno.
int write_file_atomic(const std::string& path, std::string_view text);

} // namespace sensornode
