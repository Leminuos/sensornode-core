#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <string>

struct sqlite3;

namespace sensornode::web {

class History {
public:
    explicit History(std::string path);
    ~History();

    History(const History&) = delete;
    History& operator=(const History&) = delete;

    static bool valid_range(const std::string& range);
    static bool valid_export(const std::string& range);

    // Dữ liệu biểu đồ của một khoảng thời gian, cache 15 s. null khi truy vấn lỗi.
    nlohmann::json range(const std::string& range, std::int64_t now_ms);

    // Chuỗi rỗng khi truy vấn lỗi.
    std::string export_rows(const std::string& range, std::int64_t now_ms);

    // 0 khi chưa có mẫu hợp lệ hoặc truy vấn lỗi.
    std::int64_t last_ok(const char* column);

private:
    struct CachedRange {
        std::int64_t   at_ms = 0;
        nlohmann::json rows  = nullptr;
    };

    nlohmann::json query_range(const std::string& range, std::int64_t now_ms);
    bool open();
    void close();

    std::string path_;
    sqlite3*    db_ = nullptr;
    std::map<std::string, CachedRange> cache_;     // theo tên khoảng: "1h", "24h"…
};

} // namespace sensornode::web
