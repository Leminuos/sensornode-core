#pragma once

namespace sensornode::web {

enum class WebError {
    none,
    unavailable,    // không nói chuyện được với daemon hoặc wpa_supplicant
    timeout,        // không có trả lời hoặc kết quả trong thời gian chờ
    rejected,       // daemon trả lời ok=false
    busy,           // đang có thao tác Wi-Fi khác
    invalid_value,  // SSID/PSK sai hoặc wpa_supplicant từ chối lệnh
    auth_failed,    // sai mật khẩu Wi-Fi
};

inline const char* error_name(WebError error) {
    switch (error) {
    case WebError::none:          return "";
    case WebError::unavailable:   return "unavailable";
    case WebError::timeout:       return "timeout";
    case WebError::rejected:      return "rejected";
    case WebError::busy:          return "busy";
    case WebError::invalid_value: return "invalid_value";
    case WebError::auth_failed:   return "auth_failed";
    }
    return "unknown error";
}

} // namespace sensornode::web
