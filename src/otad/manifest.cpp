/*
 * Manifest firmware trên MQTT
 * ===========================
 *
 * Topic       ota/latest (mặc định), retained
 * Payload     cùng nội dung GET /manifest.json của OTA server
 *
 *   {"version":"0.3.0","url":"http://192.168.137.10:8000/release/x-0.3.0.swu",
 *    "size":47127040,"sha256":"075bcf..."}
 *
 *   +---------+--------+----------+------------------------------------------------+
 *   | key     | kiểu   | bắt buộc | kiểm tra                                       |
 *   +=========+========+==========+================================================+
 *   | version | string | có       | 1..64 ký tự [0-9A-Za-z.+_~-], có chữ số đầu    |
 *   | url     | string | có       | như lệnh install: http(s), không khoảng trắng  |
 *   | size    | int    | không    | >= 0                                           |
 *   | sha256  | string | không    | 64 ký tự hex                                   |
 *   +---------+--------+----------+------------------------------------------------+
 */

#include "otad/manifest.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <utility>

namespace sensornode::ota {

using nlohmann::json;

namespace {

constexpr std::size_t kMaxPayload    = 4096;
constexpr std::size_t kMaxVersionLen = 64;
constexpr std::size_t kMaxUrlLen     = 1024;


bool valid_sha256(const std::string& hex) {
    return hex.size() == 64 && std::all_of(hex.begin(), hex.end(), [](unsigned char ch) {
        return std::isxdigit(ch);
    });
}

std::uint64_t leading_number(std::string_view part) {
    std::uint64_t n = 0;
    for (const char c : part) {
        if (!std::isdigit(static_cast<unsigned char>(c))) break;
        n = std::min<std::uint64_t>(n * 10 + static_cast<std::uint64_t>(c - '0'), 1'000'000'000);
    }
    return n;
}

std::string_view next_part(std::string_view& rest) {
    const auto dot = rest.find('.');
    const std::string_view part = rest.substr(0, dot);
    rest = dot == std::string_view::npos ? std::string_view{} : rest.substr(dot + 1);
    return part;
}

} // namespace

bool valid_version(const std::string& version) {
    if (version.empty() || version.size() > kMaxVersionLen) return false;
    if (!std::isdigit(static_cast<unsigned char>(version.front()))) return false;
    return std::all_of(version.begin(), version.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '.' || ch == '+' || ch == '_' || ch == '~' || ch == '-';
    });
}

bool valid_url(std::string_view url) {
    if (url.empty() || url.size() > kMaxUrlLen) return false;
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;
    return std::none_of(url.begin(), url.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; });
}

int compare_versions(std::string_view left, std::string_view right) {
    while (!left.empty() || !right.empty()) {
        const auto left_number = leading_number(next_part(left));
        const auto right_number = leading_number(next_part(right));
        if (left_number != right_number) return left_number < right_number ? -1 : 1;
    }
    return 0;
}

OtaError parse_manifest(std::string_view payload, Manifest& out) {
    if (payload.size() > kMaxPayload) return OtaError::payload_too_large;

    const json j = json::parse(payload, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return OtaError::invalid_json;

    Manifest m;

    const auto version = j.find("version");
    if (version == j.end() || !version->is_string() || !valid_version(version->get<std::string>())) {
        return OtaError::invalid_version;
    }
    m.version = version->get<std::string>();

    const auto url = j.find("url");
    if (url == j.end() || !url->is_string() || !valid_url(url->get_ref<const std::string&>())) {
        return OtaError::invalid_url;
    }
    m.url = url->get<std::string>();

    const auto size = j.find("size");
    if (size != j.end()) {
        if (!size->is_number_unsigned()) return OtaError::invalid_size;
        m.size = size->get<std::uint64_t>();
    }

    const auto sha = j.find("sha256");
    if (sha != j.end()) {
        if (!sha->is_string() || !valid_sha256(sha->get<std::string>())) return OtaError::invalid_sha256;
        m.sha256 = sha->get<std::string>();
        std::transform(m.sha256.begin(), m.sha256.end(), m.sha256.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }

    out = std::move(m);
    return OtaError::none;
}

} // namespace sensornode::ota
