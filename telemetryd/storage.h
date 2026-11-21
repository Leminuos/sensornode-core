#pragma once

#include "telemetryd/sensors.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace sensornode {

constexpr std::chrono::hours    kRawRetention{24 * 7};       // giữ dữ liệu thô 7 ngày
constexpr std::chrono::hours    kHourlyRetention{24 * 365};  // giữ dữ liệu theo giờ 1 năm
constexpr std::chrono::minutes  kMaintenanceInterval{60};    // bảo trì mỗi 60 phút

struct MaintenanceStats {
    int hours_aggregated = 0;   // số giờ vừa được gộp
    int raw_purged       = 0;   // số dòng đã xoá
    int hourly_purged    = 0;   // số dòng theo giờ đã xoá
};

/* Storage là lớp lưu trữ dữ liệu cảm biến của telemetryd
 *
 * Daemon là writer duy nhất, UI mở DB read-only để đọc lịch sử.
 */
class Storage {
public:
    explicit Storage(const std::string& path);
    ~Storage();

    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    bool insert(const Sample& sample);
    bool maintenance(std::int64_t now_ms, MaintenanceStats& stats);

    std::vector<Sample> pending(std::int64_t after_ms, std::int64_t until_ms, int limit);

    std::int64_t forward_cursor();
    bool save_forward_cursor(std::int64_t ts_ms);

    // Số mẫu có ts lớn hơn ts_ms, -1 nếu truy vấn lỗi.
    std::int64_t count_after(std::int64_t ts_ms);

    const char* errmsg() const;

private:
    struct DbClose   { void operator()(sqlite3* db) const; };
    struct StmtFinal { void operator()(sqlite3_stmt* st) const; };
    using Stmt = std::unique_ptr<sqlite3_stmt, StmtFinal>;

    std::unique_ptr<sqlite3, DbClose> db_;
    Stmt insert_;
    Stmt last_hour_;
    Stmt aggregate_;
    Stmt purge_raw_;
    Stmt purge_hourly_;
    Stmt pending_;
    Stmt load_cursor_;
    Stmt save_cursor_;
    Stmt count_after_;
    std::string last_error_;

    void open(const std::string& path);
    void configure();
    void migrate();

    int  exec_sql(const std::string& sql);
    Stmt prepare(const char* sql);
    bool step_done(sqlite3_stmt* stmt);
};

std::int64_t wall_now_ms();

} // namespace sensornode
