#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <optional>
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

    std::optional<nlohmann::json> range(const std::string& range, std::int64_t now_ms);

    std::optional<std::string> export_rows(const std::string& range, std::int64_t now_ms);

    std::optional<std::int64_t> last_ok(const char* column);

private:
    bool open();
    void close();

    std::string path_;
    sqlite3*    db_ = nullptr;
};

} // namespace sensornode::web
