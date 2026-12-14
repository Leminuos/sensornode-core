#include "webd/history.h"

#include "common/core/log.h"

#include <sqlite3.h>

#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace sensornode::web {

using nlohmann::json;

namespace {

struct RangeSpec {
    const char*  name;
    std::int64_t span_ms;
    std::int64_t bucket_ms;
};

constexpr std::int64_t kHour = 3600 * 1000;
constexpr std::int64_t kDay  = 24 * kHour;

constexpr std::int64_t kCacheTtlMs = 15000;

const RangeSpec kRanges[] = {
    {"1h",  kHour,     60 * 1000},
    {"6h",  6 * kHour, 5 * 60 * 1000},
    {"24h", kDay,      15 * 60 * 1000},
    {"7d",  7 * kDay,  kHour},
};

const RangeSpec* find_range(const std::string& name) {
    for (const auto& r : kRanges) {
        if (name == r.name) return &r;
    }
    return nullptr;
}

std::int64_t export_span(const std::string& range) {
    if (range == "24h") return kDay;
    if (range == "7d")  return 7 * kDay;
    if (range == "30d") return 30 * kDay;
    if (range == "all") return 0;
    return -1;
}

class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &st_, nullptr) != SQLITE_OK) {
            SN_LOG_ERR("db", "prepare failed: %s", sqlite3_errmsg(db));
            st_ = nullptr;
        }
    }
    ~Stmt() { sqlite3_finalize(st_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    explicit operator bool() const { return st_ != nullptr; }
    sqlite3_stmt* get() const { return st_; }

private:
    sqlite3_stmt* st_ = nullptr;
};

json column(sqlite3_stmt* st, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) return nullptr;
    return sqlite3_column_double(st, i);
}

void append_number(std::string& out, sqlite3_stmt* st, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) {
        out += "null";
        return;
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", sqlite3_column_double(st, i));
    out += buf;
}

} // namespace

History::History(std::string path) : path_(std::move(path)) {}

History::~History() {
    close();
}

bool History::valid_range(const std::string& range) {
    return find_range(range) != nullptr;
}

bool History::valid_export(const std::string& range) {
    return export_span(range) >= 0;
}

bool History::open() {
    if (db_) return true;
    if (sqlite3_open_v2(path_.c_str(), &db_, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) {
        SN_LOG_WARN("db", "open failed: %s path=%s", db_ ? sqlite3_errmsg(db_) : "out of memory", path_.c_str());
        close();
        return false;
    }
    sqlite3_busy_timeout(db_, 200);
    return true;
}

void History::close() {
    if (db_) sqlite3_close(db_);
    db_ = nullptr;
}

json History::range(const std::string& name, std::int64_t now_ms) {
    CachedRange& cached = cache_[name];
    if (cached.rows.is_null() || now_ms - cached.at_ms > kCacheTtlMs) {
        json rows = query_range(name, now_ms);
        if (rows.is_null()) return nullptr;
        cached = {now_ms, std::move(rows)};
    }
    return cached.rows;
}

json History::query_range(const std::string& name, std::int64_t now_ms) {
    const RangeSpec* r = find_range(name);
    if (!r) return nullptr;

    const std::int64_t n    = r->span_ms / r->bucket_ms;
    const std::int64_t to   = (now_ms / r->bucket_ms + 1) * r->bucket_ms;
    const std::int64_t from = to - n * r->bucket_ms;

    json points = json::array();
    for (std::int64_t i = 0; i < n; ++i) {
        points.push_back({from + i * r->bucket_ms, nullptr, nullptr, nullptr});
    }
    json st = {{"temp", nullptr}, {"humi", nullptr}, {"lux", nullptr}};
    const auto result = [&](std::int64_t count) {
        return json{{"range", name}, {"bucket_ms", r->bucket_ms}, {"from", from}, {"to", to},
                    {"points", std::move(points)}, {"stats", std::move(st)}, {"samples", count}};
    };

    // Thiết bị mới flash chưa có DB: trả về khoảng trống thay vì lỗi.
    if (!open()) return result(0);

    Stmt buckets(db_, R"sql(
        SELECT (ts - ?1) / ?2 AS i, AVG(temp_c), AVG(humi_rh), AVG(lux)
        FROM samples WHERE ts >= ?1 AND ts < ?3
        GROUP BY i
    )sql");
    Stmt stats(db_, R"sql(
        SELECT COUNT(*),
               MIN(temp_c),  AVG(temp_c),  MAX(temp_c),
               MIN(humi_rh), AVG(humi_rh), MAX(humi_rh),
               MIN(lux),     AVG(lux),     MAX(lux)
        FROM samples WHERE ts >= ?1 AND ts < ?2
    )sql");
    if (!buckets || !stats) {
        close();
        return nullptr;
    }

    sqlite3_bind_int64(buckets.get(), 1, from);
    sqlite3_bind_int64(buckets.get(), 2, r->bucket_ms);
    sqlite3_bind_int64(buckets.get(), 3, to);
    int rc;
    while ((rc = sqlite3_step(buckets.get())) == SQLITE_ROW) {
        const std::int64_t i = sqlite3_column_int64(buckets.get(), 0);
        if (i < 0 || i >= n) continue;
        auto& p = points[static_cast<std::size_t>(i)];
        p[1] = column(buckets.get(), 1);
        p[2] = column(buckets.get(), 2);
        p[3] = column(buckets.get(), 3);
    }
    if (rc != SQLITE_DONE) {
        SN_LOG_ERR("db", "history query failed: %s", sqlite3_errmsg(db_));
        return nullptr;
    }

    sqlite3_bind_int64(stats.get(), 1, from);
    sqlite3_bind_int64(stats.get(), 2, to);
    std::int64_t count = 0;
    if (sqlite3_step(stats.get()) == SQLITE_ROW) {
        count = sqlite3_column_int64(stats.get(), 0);
        const char* keys[] = {"temp", "humi", "lux"};
        for (int q = 0; q < 3; ++q) {
            const int c = 1 + q * 3;
            if (sqlite3_column_type(stats.get(), c) == SQLITE_NULL) continue;
            st[keys[q]] = {{"min", column(stats.get(), c)}, {"avg", column(stats.get(), c + 1)},
                           {"max", column(stats.get(), c + 2)}};
        }
    }

    return result(count);
}

std::string History::export_rows(const std::string& range, std::int64_t now_ms) {
    const std::int64_t span = export_span(range);
    if (span < 0 || !open()) return {};
    const std::int64_t from = span == 0 ? 0 : now_ms - span;

    Stmt first(db_, "SELECT COALESCE(MIN(ts), ?1) FROM samples");
    Stmt hourly(db_, R"sql(
        SELECT hour_ts, temp_avg, humi_avg, lux_avg FROM samples_hourly
        WHERE hour_ts >= ?1 AND hour_ts < ?2 ORDER BY hour_ts
    )sql");
    Stmt raw(db_, "SELECT ts, temp_c, humi_rh, lux FROM samples WHERE ts >= ?1 ORDER BY ts");
    if (!first || !hourly || !raw) {
        close();
        return {};
    }

    // samples_hourly chỉ dùng cho phần cũ hơn mẫu thô đầu tiên, tránh trùng giờ.
    sqlite3_bind_int64(first.get(), 1, now_ms);
    const std::int64_t raw_from = sqlite3_step(first.get()) == SQLITE_ROW ? sqlite3_column_int64(first.get(), 0) : now_ms;

    std::string out = "{\"rows\":[";
    bool comma = false;
    const auto dump = [&](sqlite3_stmt* st) {
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            if (comma) out += ',';
            comma = true;
            out += '[';
            out += std::to_string(sqlite3_column_int64(st, 0));
            for (int i = 1; i <= 3; ++i) {
                out += ',';
                append_number(out, st, i);
            }
            out += ']';
        }
        return rc == SQLITE_DONE;
    };

    sqlite3_bind_int64(hourly.get(), 1, from);
    sqlite3_bind_int64(hourly.get(), 2, raw_from / kHour * kHour);
    sqlite3_bind_int64(raw.get(), 1, from);
    if (!dump(hourly.get()) || !dump(raw.get())) {
        SN_LOG_ERR("db", "export query failed: %s", sqlite3_errmsg(db_));
        return {};
    }
    out += "]}";
    return out;
}

std::int64_t History::last_ok(const char* column) {
    if (!open()) return 0;
    const std::string sql = std::string("SELECT COALESCE(MAX(ts), 0) FROM samples WHERE ") + column + " IS NOT NULL";
    Stmt st(db_, sql.c_str());
    if (!st || sqlite3_step(st.get()) != SQLITE_ROW) return 0;
    return sqlite3_column_int64(st.get(), 0);
}

} // namespace sensornode::web
