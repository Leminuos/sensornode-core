#pragma once

#include "otad/error.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace sensornode::ota {

struct Manifest {
    std::string                  version;
    std::string                  url;
    std::optional<std::uint64_t> size;
    std::string                  sha256;   // rỗng nếu manifest không có

    bool operator==(const Manifest& o) const {
        return version == o.version && url == o.url && size == o.size && sha256 == o.sha256;
    }
};

// Chỉ ghi vào out khi payload là manifest hợp lệ.
OtaError parse_manifest(std::string_view payload, Manifest& out);

// So từng cụm số theo dấu chấm, "0.10.0" > "0.9.1"; < 0, 0, > 0 như strcmp.
int compare_versions(std::string_view left, std::string_view right);

// http(s) url không có khoảng trắng và ký tự điều khiển.
bool valid_url(std::string_view url);

// 1 đến 64 ký tự [0-9A-Za-z.+_~-], bắt đầu bằng chữ số.
bool valid_version(const std::string& version);

} // namespace sensornode::ota
