#pragma once

#include "webd/history.h"
#include "webd/http_server.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace sensornode::web {

/**
 * GET /api/state, /api/history, /api/export.
 */
class DataApi {
public:
    using SnapshotReader = std::function<nlohmann::json()>;

    DataApi(HttpServer& http, History& history, SnapshotReader snapshot);

    DataApi(const DataApi&) = delete;
    DataApi& operator=(const DataApi&) = delete;

private:
    void get_history(const HttpRequest& req, HttpResponse response);
    void get_export(const HttpRequest& req, HttpResponse response);

    History&       history_;
    SnapshotReader snapshot_;

    std::map<std::string, std::pair<std::int64_t, nlohmann::json>> history_cache_;
};

} // namespace sensornode::web
