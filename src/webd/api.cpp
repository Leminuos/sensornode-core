#include "webd/api.h"

#include "common/core/log.h"

#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto         kPollPeriod     = 5s;      // đọc mạng/giờ
constexpr auto         kPingPeriod     = 5s;      // SSE ping
constexpr auto         kIntervalWait   = 3s;      // chờ telemetryd đổi chu kỳ
constexpr std::int64_t kHistoryTtlMs   = 15000;   // cache lịch sử
constexpr std::size_t  kMaxLogEntries  = 100;     // tối đa 100 dòng log
constexpr std::int64_t kMaxUpload      = 128LL * 1024 * 1024;  // file .swu tối đa 128 MB
constexpr std::int64_t kUploadReserve  = 8LL * 1024 * 1024;    // 8 MB cho DB và journal
constexpr std::size_t  kSwuHead        = 64 * 1024;            // 64 KB đầu file để đọc version

// Bảng translate tên setting giữa settingsd và web
const std::pair<const char*, const char*> kSettingKeys[] = {
    {"brightness",       "brightness"},
    {"auto_mode",        "auto_mode"},
    {"temperature_unit", "unit"},
    {"language",         "language"},
    {"location",         "city"},
    {"timezone",         "timezone"},
    {"auto_dim_min",     "dim"},
};

const char* web_key(const std::string& core) {
    for (const auto& [c, w] : kSettingKeys) {
        if (core == c) return w;
    }
    return nullptr;
}

const char* core_key(const std::string& web) {
    for (const auto& [c, w] : kSettingKeys) {
        if (web == w) return c;
    }
    return nullptr;
}

/* Translate thời gian tự giảm sáng màn hình
 * + Core lưu số phút dạng 0, 1, 5, 15
 * + web dùng chuỗi "off", "1m", "5m", "15m"
 */
json dim_to_web(const json& minutes) {
    if (!minutes.is_number_integer()) return nullptr;
    const int count = minutes.get<int>();
    return count <= 0 ? std::string("off") : std::to_string(count) + "m";
}

json dim_to_core(const json& web_value) {
    if (web_value == "off") return 0;
    if (web_value == "1m")  return 1;
    if (web_value == "5m")  return 5;
    if (web_value == "15m") return 15;
    return nullptr;
}

// Transalte chuỗi lỗi của daemon thành HTTP status thống nhất
bool busy_error(const std::string& code) {
    return code == "busy" || code == "reboot pending" || code == "trial boot" || code == "already rebooting" ||
           code == "no update installed";
}

void reply_daemon_error(Reply& reply, const DaemonLink::Result& result) {
    if (result.error != WebError::rejected)  reply.error(503, "daemon_unavailable");
    else if (busy_error(result.code))        reply.error(409, "busy");
    else if (result.code == "invalid value") reply.error(400, "invalid_value");
    else                                reply.error(400, "bad_request");
}

/* Đọc version firmware từ phần đầu của file .swu được upload.
 *
 * File .swu là một archive cpio định dạng"newc". Entry đầu tiên bắt buộc
 * phải là sw_description, file này là file mô tả chứa version firmware.
 * 
 * Mỗi entry cpio newc bắt đầu bằng header 110 byte ASCII:
 *
 *      offset  độ dài  trường
 *      0       6       magic 070701
 *      6       8       ino
 *      14      8       mode
 *      ...
 *      54      8       filesize      <- kích thước dữ liệu
 *      ...
 *      94      8       namesize
 *      102     8       check
 *      110     ...     tên file (padding tới bội số của 4)
 *              ...     dữ liệu file
 */
std::string swu_version(const std::string& head) {
    if (head.size() < 110 || head.compare(0, 6, "070701") != 0) return {}; // không phải cpio newc
    
    const auto hex_field = [&](std::size_t offset) {
        return std::strtoul(head.substr(offset, 8).c_str(), nullptr, 16);
    };
    
    const std::size_t size = hex_field(54), namesize = hex_field(94);
    if (namesize < 1 || head.compare(110, namesize - 1, "sw-description") != 0) return {};
    const std::size_t data_offset = (110 + namesize + 3) / 4 * 4;

    if (data_offset >= head.size()) return {};
    const std::string description = head.substr(data_offset, size);

    const auto key = description.find("version");
    if (key == std::string::npos) return "?";   // không tìm thấy
    const auto open_quote  = description.find('"', key);
    const auto close_quote = open_quote == std::string::npos ? open_quote : description.find('"', open_quote + 1);
    if (close_quote == std::string::npos) return "?";
    return description.substr(open_quote + 1, close_quote - open_quote - 1);
}

// Kiểm tra version có hợp lệ không trước khi gửi cho otad.
bool valid_version(const std::string& version) {
    if (version.empty() || version.size() > 64) return false;
    if (!std::isdigit(static_cast<unsigned char>(version.front()))) return false;
    return std::all_of(version.begin(), version.end(),
                       [](unsigned char ch) { return std::isalnum(ch) || std::strchr(".+_~-", ch); });
}

// Phân loại nguồn log để lọc trên web
const char* source_of(const json& entry) {
    const std::string unit = entry.value("_SYSTEMD_UNIT", "");
    if (unit.find("otad") != std::string::npos) return "ota";
    const json& message = entry.contains("MESSAGE") ? entry["MESSAGE"] : json();
    const std::string msg = message.is_string() ? message.get<std::string>() : std::string();
    if (msg.rfind("mqtt:", 0) == 0 || msg.rfind("forward:", 0) == 0) return "mqtt";
    return "sensor";
}

// journald ghi MESSAGE dạng mảng byte khi nội dung không phải UTF-8 hợp lệ.
std::string message_of(const json& message) {
    if (message.is_string()) return message.get<std::string>();
    std::string text;
    if (message.is_array()) {
        for (const auto& byte : message) {
            if (byte.is_number_integer()) text.push_back(static_cast<char>(byte.get<int>()));
        }
    }
    return text;
}

} // namespace

Api::Api(EventLoop& loop, HttpServer& http, History& history, Daemons daemons, Options opts)
    : loop_(loop),
      http_(http),
      history_(history),
      d_(daemons),
      opts_(std::move(opts)),
      poll_timer_(loop, [this](std::uint64_t) { poll_system(); }),
      ping_timer_(loop, [this](std::uint64_t) { emit("ping", {{"ts", wall_ms()}}); }) {
    device_ = read_device(opts_.paths);
    device_["build"]   = opts_.build;
    device_["node"]    = nullptr;
    device_["mac"]     = nullptr;
    device_["boot_ts"] = boot_time_ms();
    sensors_ = {{"sht30", {{"ok", false}, {"last_ok_ts", nullptr}, {"error", nullptr}}},
                {"bh1750", {{"ok", false}, {"last_ok_ts", nullptr}, {"error", nullptr}}}};
    network_ = read_network(opts_.paths);
    time_    = read_time();

    d_.telemetry.on_message([this](const json& msg) { on_telemetry(msg); });
    d_.settings.on_message([this](const json& msg) { on_settings(msg); });
    d_.ota.on_message([this](const json& msg) { on_ota(msg); });
    for (DaemonLink* link : {&d_.telemetry, &d_.settings, &d_.ota, &d_.power}) {
        link->on_down([this, link]() {
            SN_LOG_WARN("ipc", "%s went away", link->name().c_str());
            emit_state();
        });
    }
    routes();
}

// Bắt đầu kết nối với daemon và bật các timer định kỳ.
void Api::start() {
    for (DaemonLink* link : {&d_.telemetry, &d_.settings, &d_.ota, &d_.power}) link->start();
    if (network_["wifi"].is_object()) d_.wifi.start();
    poll_timer_.start_periodic(kPollPeriod);
    ping_timer_.start_periodic(kPingPeriod);
}

json Api::web_settings() const {
    if (!settings_.is_object()) return nullptr;
    json out = json::object();
    for (const auto& [key, value] : settings_.items()) {
        const char* web = web_key(key);
        if (!web) continue;
        out[web] = key == "auto_dim_min" ? dim_to_web(value) : value;
    }
    return out;
}

json Api::web_ota() const {
    if (!ota_.is_object()) return nullptr;
    const std::string state = ota_.value("state", "idle");
    return {
        {"state",     state},
        {"percent",   ota_.value("percent", json())},
        {"url",       ota_.value("url", json())},
        {"error",     ota_.value("error", json())},
        {"failed_in", ota_.value("failed_in", json())},
        {"version",   ota_.value("version", json())},
        {"available", ota_.value("available", json())},
        {"source",    ota_.value("source", json())},
    };
}

json Api::web_rollback() const {
    if (!ota_.is_object()) return nullptr;
    const json& version = ota_.contains("rolled_back") ? ota_["rolled_back"] : json();
    if (!version.is_string()) return nullptr;
    return {{"version", version}};
}

json Api::web_telemetry() const {
    return {{"interval_ms", interval_ms_ > 0 ? json(interval_ms_) : json(nullptr)}, {"sensors", sensors_}};
}

json Api::ota_event() const {
    return {{"ota", web_ota()}, {"system", system_}, {"rollback", web_rollback()}};
}

// Snapshot toàn bộ trạng thái
json Api::state() const {
    return {
        {"now",       wall_ms()},
        {"device",    device_},
        {"telemetry", web_telemetry()},
        {"latest",    latest_},
        {"mqtt",      mqtt_},
        {"settings",  web_settings()},
        {"ota",       web_ota()},
        {"system",    system_},
        {"rollback",  web_rollback()},
        {"network",   network_},
        {"time",      time_},
    };
}

// Gửi một sự kiện SSE tới mọi trình duyệt đang mở.
void Api::emit(const char* event, const json& data) {
    if (http_.sse_count() == 0) return; // không ai nghe thì không cần dump JSON
    http_.sse_broadcast(event, data.dump(-1, ' ', false, json::error_handler_t::replace));
}

void Api::emit_state() {
    emit("state", state());
}

void Api::on_telemetry(const json& msg) {
    const std::string type = msg.value("type", "");
    if (type == "hello") {
        device_["node"] = msg.value("node", json());
        device_["mac"]  = msg.value("mac", json());
        interval_ms_    = msg.value("interval_ms", std::int64_t{0});
        const json broker = msg.value("broker", json());
        mqtt_ = {{"state", msg.value("mqtt", "disabled")},
                 {"host", broker.is_object() ? broker.value("host", json()) : json()},
                 {"port", broker.is_object() ? broker.value("port", json()) : json()},
                 {"last_publish_ts", msg.value("last_publish_ts", json())},
                 {"queued", msg.value("queued", json())}};
        d_.telemetry.call({{"cmd", "get_latest"}}, [this](const DaemonLink::Result& result) {
            if (result.ok() && result.reply.contains("sample")) {
                latest_ = result.reply["sample"];
                update_sensors(latest_);
            }
            emit_state();
        });
        emit_state();
    } else if (type == "sample") {
        json sample = msg;
        sample.erase("type");
        latest_ = sample;
        if (update_sensors(latest_)) emit("telemetry", web_telemetry());
        emit("sample", latest_);
    } else if (type == "interval") {
        interval_ms_ = msg.value("interval_ms", interval_ms_);
        emit("telemetry", web_telemetry());
    } else if (type == "mqtt") {
        const json broker = msg.value("broker", json());
        mqtt_ = {{"state", msg.value("state", "disabled")},
                 {"host", broker.is_object() ? broker.value("host", json()) : json()},
                 {"port", broker.is_object() ? broker.value("port", json()) : json()},
                 {"last_publish_ts", msg.value("last_publish_ts", json())},
                 {"queued", msg.value("queued", json())}};
        emit("mqtt", mqtt_);
    }
}

// Trả về true khi trạng thái một cảm biến đổi.
bool Api::update_sensors(const json& sample) {
    static const std::pair<const char*, const char*> kSensors[] = {{"sht30", "temp_c"}, {"bh1750", "lux"}};
    bool changed = false;
    const std::int64_t ts = sample.value("ts", std::int64_t{0});
    for (const auto& [id, column] : kSensors) {
        json& sensor = sensors_[id];

        // Mỗi cảm biến được đại diện bởi một cột trong sample
        const bool ok = sample.contains(column) && !sample[column].is_null();
        json error = nullptr;

        // Cảm biến lỗi thì telemetryd ghi null vào cột đó và thêm mục vào errors.
        if (sample.contains("errors")) {
            for (const auto& entry : sample["errors"]) {
                if (entry.value("sensor", "") == id) error = entry.value("error", json());
            }
        }

        if (sensor["ok"] != ok || sensor["error"] != error) changed = true;
        sensor["ok"]    = ok;
        sensor["error"] = error;
        if (ok) {
            sensor["last_ok_ts"] = ts;
        } else if (sensor["last_ok_ts"].is_null()) {
            const auto last = history_.last_ok(column);
            if (last && *last > 0) sensor["last_ok_ts"] = *last;
        }
    }
    return changed;
}

void Api::on_settings(const json& msg) {
    const std::string type = msg.value("type", "");
    if (type == "hello") {
        settings_ = msg.value("settings", json());
        emit_state();
    } else if (type == "changed") {
        settings_ = msg.value("settings", settings_);
        json keys = json::array();
        for (const auto& key : msg.value("keys", json::array())) {
            if (!key.is_string()) continue;
            if (const char* web = web_key(key.get<std::string>())) keys.push_back(web);
        }
        if (!keys.empty()) {
            emit("settings", {{"settings", web_settings()}, {"changed", keys}, {"source", msg.value("source", json())}});
        }
    }
}

void Api::on_ota(const json& msg) {
    const std::string type = msg.value("type", "");
    if (type == "hello") {
        ota_ = msg.value("ota", json());
        refresh_system();
        emit_state();
    } else if (type == "system") {
        system_ = msg.value("system", system_);
        emit("ota", ota_event());
    } else if (msg.contains("ota")) {
        ota_ = msg["ota"];
        // active_slot và ustate đổi khi cài xong hoặc lúc reboot, nên hỏi lại status.
        if (type == "state") refresh_system();
        else emit("ota", ota_event());
    }
}

void Api::publish_network(json net) {
    if (net == network_) return;
    network_ = std::move(net);
    emit("network", network_);
}

void Api::refresh_system() {
    d_.ota.call({{"cmd", "status"}}, [this](const DaemonLink::Result& result) {
        if (result.ok()) {
            system_ = result.reply.value("system", system_);
            if (system_.is_object()) system_.erase("errors");
            ota_ = result.reply.value("ota", ota_);
        }
        emit("ota", ota_event());
    });
}

// Mỗi 5 s đọc trạng thái mạng và giờ. 
void Api::poll_system() {
    json net = read_network(opts_.paths);
    // Tên mạng, tín hiệu, bảo mật chỉ wpa_supplicant biết.
    if (net["wifi"].is_object() && d_.wifi.available()) {
        d_.wifi.status([this, net](const json& wifi_status) mutable {
            if (wifi_status.is_object()) {
                json& wifi = net["wifi"];
                wifi["connected"] = wifi_status["connected"].get<bool>() && wifi["connected"].get<bool>();
                for (const char* key : {"ssid", "signal_dbm", "security"}) wifi[key] = wifi_status[key];
            }
            publish_network(std::move(net));
        });
    } else {
        publish_network(std::move(net));
    }
    json now_time = read_time();
    if (now_time != time_) {
        time_ = std::move(now_time);
        emit("time", time_);
    }
}

// Đăng ký mọi endpoint HTTP với HttpServer
void Api::routes() {
    http_.sse("/api/events", [this](HttpServer::SseId id) {
        http_.sse_send(id, "state", state().dump(-1, ' ', false, json::error_handler_t::replace));
    });

    http_.route("GET", "/api/state", [this](const Request&, Reply reply) { reply.json(200, state()); });
    http_.route("GET", "/api/history", [this](const Request& req, Reply reply) { history(req, std::move(reply)); });
    http_.route("GET", "/api/export", [this](const Request& req, Reply reply) { export_rows(req, std::move(reply)); });
    http_.route("GET", "/api/logs", [this](const Request& req, Reply reply) { logs(req, std::move(reply)); });
    http_.route("GET", "/api/system", [this](const Request&, Reply reply) {
        json resources = read_resources(opts_.paths);
        resources["uptime_s"] = (wall_ms() - boot_time_ms()) / 1000;
        resources["kernel"]   = device_["kernel"];
        reply.json(200, resources);
    });

    http_.route("PUT", "/api/settings", [this](const Request& req, Reply reply) {
        put_settings(req, std::move(reply));
    });
    http_.route("POST", "/api/settings/reset", [this](const Request&, Reply reply) {
        reset_settings(std::move(reply));
    });

    http_.route("POST", "/api/ota/check", [this](const Request&, Reply reply) {
        d_.ota.call({{"cmd", "check"}}, [this, reply](const DaemonLink::Result& result) mutable {
            const char* outcome = "failed";
            if (result.ok()) outcome = result.reply.value("available", json()).is_null() ? "latest" : "available";
            reply.json(200, {{"result", outcome}, {"at", wall_ms()}});
        }, 10s);
    });
    http_.route("POST", "/api/ota/install", [this](const Request& req, Reply reply) {
        const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        if (!body.is_object()) return reply.error(400, "bad_request");
        json cmd = {{"cmd", "install"}};
        if (body.contains("url")) {
            if (!body["url"].is_string()) return reply.error(400, "bad_request");
            cmd["url"] = body["url"];
        }
        ota_command(std::move(cmd), std::move(reply));
    });
    http_.route("POST", "/api/ota/reboot", [this](const Request&, Reply reply) {
        ota_command({{"cmd", "reboot"}}, std::move(reply));
    });
    http_.route("POST", "/api/ota/rollback/dismiss", [this](const Request&, Reply reply) {
        ota_command({{"cmd", "dismiss_rollback"}}, std::move(reply));
    });
    http_.route("POST", "/api/system/restart", [this](const Request&, Reply reply) { restart(std::move(reply)); });

    http_.route("PUT", "/api/mqtt", [this](const Request& req, Reply reply) { put_mqtt(req, std::move(reply)); });
    http_.route("POST", "/api/mqtt/test", [this](const Request& req, Reply reply) {
        test_mqtt(req, std::move(reply));
    });
    http_.upload("/api/ota/upload", [this](const Request& req, Reply& reply) { return open_upload(req, reply); });

    http_.route("POST", "/api/wifi/scan", [this](const Request&, Reply reply) {
        if (!network_["wifi"].is_object()) return reply.error(404, "not_found");
        d_.wifi.scan([this, reply](const json& result, WebError error) mutable { wifi_reply(reply, result, error); });
    });
    http_.route("POST", "/api/wifi/connect", [this](const Request& req, Reply reply) {
        if (!network_["wifi"].is_object()) return reply.error(404, "not_found");
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("ssid") || !body["ssid"].is_string() ||
            (body.contains("psk") && !body["psk"].is_string()) ||
            (body.contains("hidden") && !body["hidden"].is_boolean())) {
            return reply.error(400, "bad_request");
        }
        d_.wifi.connect(body["ssid"].get<std::string>(), body.value("psk", ""), body.value("hidden", false),
                        [this, reply](const json& result, WebError error) mutable {
            wifi_reply(reply, result, error);
        });
    });
    http_.route("POST", "/api/wifi/forget", [this](const Request&, Reply reply) {
        if (!network_["wifi"].is_object()) return reply.error(404, "not_found");
        d_.wifi.forget([this, reply](const json& result, WebError error) mutable { wifi_reply(reply, result, error); });
    });
}

void Api::put_settings(const Request& req, Reply reply) {
    const json body = json::parse(req.body, nullptr, false);
    if (!body.is_object() || body.empty()) return reply.error(400, "bad_request");

    std::vector<std::pair<std::string, json>> sets;
    std::int64_t interval_s = 0;
    for (const auto& [web, value] : body.items()) {
        if (web == "interval_s") {
            if (!value.is_number_integer()) return reply.error(400, "invalid_value");
            interval_s = value.get<std::int64_t>();
            if (interval_s != 5 && interval_s != 10 && interval_s != 30 && interval_s != 60) {
                return reply.error(400, "invalid_value");
            }
            continue;
        }
        const char* core = core_key(web);
        // Độ sáng chỉ đổi trên màn hình thiết bị.
        if (!core || web == "brightness") return reply.error(400, "bad_request");
        json core_value = web == "dim" ? dim_to_core(value) : value;
        if (core_value.is_null()) return reply.error(400, "invalid_value");
        sets.emplace_back(core, std::move(core_value));
    }

    // Chạy tuần tự: chu kỳ đo trước (telemetryd phải nhận thì mới lưu), rồi tới từng key.
    struct Job {
        std::vector<std::pair<std::string, json>> sets;
        std::size_t next = 0;
        Reply reply;
        std::function<void()> step;
    };
    auto job = std::make_shared<Job>(Job{std::move(sets), 0, std::move(reply), {}});
    std::weak_ptr<Job> weak = job;
    job->step = [this, weak]() {
        auto running = weak.lock();
        if (!running) return;
        if (running->next == running->sets.size()) {
            running->reply.json(200, {{"settings", web_settings()}});
            running->step = nullptr;
            return;
        }
        const auto& [key, value] = running->sets[running->next];
        d_.settings.call({{"cmd", "set"}, {"key", key}, {"value", value}, {"source", "web"}},
                         [this, running, key = key, value = value](const DaemonLink::Result& result) {
            if (!result.ok()) {
                reply_daemon_error(running->reply, result);
                running->step = nullptr;
                return;
            }
            if (settings_.is_object()) settings_[key] = value;
            ++running->next;
            running->step();
        });
    };

    if (interval_s == 0) return job->step();

    d_.telemetry.call({{"cmd", "set_interval"}, {"interval_ms", interval_s * 1000}},
                      [this, job, interval_s](const DaemonLink::Result& result) {
        if (!result.ok()) {
            SN_LOG_WARN("api", "set_interval failed: %s", result.describe());
            job->reply.error(503, result.error == WebError::unavailable ? "daemon_unavailable" : "telemetry_timeout");
            job->step = nullptr;
            return;
        }
        interval_ms_ = interval_s * 1000;
        job->sets.insert(job->sets.begin(), {"sampling_period_s", interval_s});
        job->step();
    }, kIntervalWait);
}

// Đưa settings về mặc định, rồi báo telemetryd áp dụng chu kỳ đo mặc định ngay.
void Api::reset_settings(Reply reply) {
    d_.settings.call({{"cmd", "reset"}, {"source", "web"}}, [this, reply](const DaemonLink::Result& result) mutable {
        if (!result.ok()) {
            if (result.error != WebError::rejected) return reply.error(503, "daemon_unavailable");
            return reply.error(500, "save_failed");
        }
        settings_ = result.reply.value("settings", settings_);
        // settingsd chỉ lưu sampling_period_s, telemetryd cần được báo để đổi chu kỳ ngay.
        const json period = settings_.value("sampling_period_s", json());
        if (period.is_number_integer()) {
            d_.telemetry.call({{"cmd", "set_interval"}, {"interval_ms", period.get<std::int64_t>() * 1000}},
                              [](const DaemonLink::Result& interval_result) {
                if (!interval_result.ok()) {
                    SN_LOG_WARN("api", "set_interval after reset failed: %s", interval_result.describe());
                }
            });
        }
        reply.json(200, {{"settings", web_settings()}});
    });
}

void Api::ota_command(json cmd, Reply reply, std::chrono::milliseconds timeout) {
    d_.ota.call(std::move(cmd), [reply](const DaemonLink::Result& result) mutable {
        if (result.ok()) reply.json(200, json::object());
        else reply_daemon_error(reply, result);
    }, timeout);
}

void Api::restart(Reply reply) {
    const std::string ota_state = ota_.is_object() ? ota_.value("state", "") : std::string();
    if (ota_state == "downloading" || ota_state == "installing") return reply.error(409, "busy");
    SN_LOG_NOTICE("api", "restart requested from web");
    d_.power.call({{"cmd", "reboot"}}, [reply](const DaemonLink::Result& result) mutable {
        if (result.ok()) reply.json(200, json::object());
        else if (result.code == "reboot failed") reply.error(500, "reboot_failed");
        else reply_daemon_error(reply, result);
    }, 30s);
}

void Api::wifi_reply(Reply reply, const json& result, WebError error) {
    switch (error) {
    case WebError::none:
        reply.json(200, result.is_null() ? json::object() : result);
        poll_system();
        return;
    case WebError::unavailable:   return reply.error(503, "daemon_unavailable");
    case WebError::busy:          return reply.error(409, "busy");
    case WebError::timeout:       return reply.error(504, "timeout");
    case WebError::auth_failed:   return reply.error(400, "auth_failed");
    case WebError::rejected:
    case WebError::invalid_value: return reply.error(400, "invalid_value");
    }
}

namespace {

bool parse_broker(const std::string& body, std::string& host, int& port) {
    const json broker = json::parse(body, nullptr, false);
    if (!broker.is_object() || !broker.contains("host") || !broker["host"].is_string() || !broker.contains("port") ||
        !broker["port"].is_number_integer()) {
        return false;
    }
    host = broker["host"].get<std::string>();
    port = broker["port"].get<int>();
    const bool host_ok = !host.empty() && host.size() <= 64 &&
        std::all_of(host.begin(), host.end(),
                    [](unsigned char ch) { return std::isalnum(ch) || ch == '.' || ch == '-'; });
    return host_ok && port > 0 && port < 65536;
}

} // namespace

void Api::put_mqtt(const Request& req, Reply reply) {
    std::string host;
    int port = 0;
    if (!parse_broker(req.body, host, port)) return reply.error(400, "invalid_value");

    // settingsd phát changed, telemetryd và otad tự chuyển sang broker mới.
    d_.settings.call({{"cmd", "set"}, {"key", "mqtt_host"}, {"value", host}, {"source", "web"}},
                     [this, reply, port](const DaemonLink::Result& host_result) mutable {
        if (!host_result.ok()) return reply_daemon_error(reply, host_result);
        d_.settings.call({{"cmd", "set"}, {"key", "mqtt_port"}, {"value", port}, {"source", "web"}},
                         [reply](const DaemonLink::Result& port_result) mutable {
            if (!port_result.ok()) return reply_daemon_error(reply, port_result);
            reply.json(200, json::object());
        });
    });
}

void Api::test_mqtt(const Request& req, Reply reply) {
    std::string host;
    int port = 0;
    if (!parse_broker(req.body, host, port)) return reply.error(400, "invalid_value");
    d_.telemetry.call({{"cmd", "mqtt_test"}, {"host", host}, {"port", port}},
                      [reply](const DaemonLink::Result& result) mutable {
        if (result.ok()) return reply.json(200, json::object());
        if (result.error == WebError::unavailable) return reply.error(503, "daemon_unavailable");
        if (result.code == "busy") return reply.error(409, "busy");
        reply.error(504, "timeout");
    }, 10s);
}

std::unique_ptr<UploadSink> Api::open_upload(const Request& req, Reply& reply) {
    const std::string ota_state = ota_.is_object() ? ota_.value("state", "") : std::string();
    if (!d_.ota.up()) {
        reply.error(503, "daemon_unavailable");
        return nullptr;
    }
    if (uploading_ || ota_state == "downloading" || ota_state == "installing" || ota_state == "done" ||
        ota_state == "rebooting") {
        reply.error(409, "busy");
        return nullptr;
    }
    if (req.content_length <= 0 || req.content_length > kMaxUpload) {
        reply.error(400, "invalid_file");
        return nullptr;
    }
    struct statvfs fs{};
    if (::statvfs(opts_.upload_dir.c_str(), &fs) == 0 &&
        static_cast<std::int64_t>(fs.f_bavail) * static_cast<std::int64_t>(fs.f_frsize) < req.content_length + kUploadReserve) {
        reply.error(507, "no_space");
        return nullptr;
    }

    struct File {
        int          fd = -1;
        std::string  path;
        std::string  head;
        std::int64_t size     = 0;
        std::int64_t expected = 0;
        ~File() { if (fd >= 0) ::close(fd); }
        void discard() {
            if (fd >= 0) ::close(fd);
            fd = -1;
            ::unlink(path.c_str());
        }
    };
    auto file = std::make_shared<File>();
    file->path     = opts_.upload_dir + "/upload.swu";
    file->expected = req.content_length;
    file->fd = ::open(file->path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    if (file->fd < 0) {
        SN_LOG_ERR("api", "cannot create upload file: %s path=%s", log::errstr(errno).c_str(), file->path.c_str());
        reply.error(500, "upload_failed");
        return nullptr;
    }
    SN_LOG_NOTICE("api", "upload started size=%lld", static_cast<long long>(file->expected));
    uploading_ = true;

    auto sink = std::make_unique<UploadSink>();
    sink->write = [file](const char* data, std::size_t size) {
        if (file->head.size() < kSwuHead) file->head.append(data, std::min(size, kSwuHead - file->head.size()));
        while (size > 0) {
            const ssize_t written = ::write(file->fd, data, size);
            if (written < 0) {
                if (errno == EINTR) continue;
                SN_LOG_ERR("api", "upload write failed: %s", log::errstr(errno).c_str());
                return false;
            }
            data += written;
            size -= static_cast<std::size_t>(written);
            file->size += written;
        }
        return true;
    };
    sink->abort = [this, file]() {
        SN_LOG_WARN("api", "upload aborted received=%lld", static_cast<long long>(file->size));
        file->discard();
        uploading_ = false;
    };
    sink->finish = [this, file](Reply upload_reply) {
        uploading_ = false;
        if (file->size != file->expected || ::fsync(file->fd) != 0) {
            file->discard();
            return upload_reply.error(400, "invalid_file");
        }
        ::close(file->fd);
        file->fd = -1;
        const std::string version = swu_version(file->head);
        if (version.empty()) {
            file->discard();
            return upload_reply.error(400, "invalid_file");
        }
        SN_LOG_NOTICE("api", "upload finished size=%lld version=%s", static_cast<long long>(file->size),
                      version.c_str());
        json cmd = {{"cmd", "install"}, {"file", file->path}};
        if (valid_version(version)) cmd["version"] = version;
        d_.ota.call(std::move(cmd), [file, upload_reply](const DaemonLink::Result& result) mutable {
            if (result.ok()) return upload_reply.json(200, json::object());
            file->discard();
            if (result.code == "invalid file") upload_reply.error(400, "invalid_file");
            else reply_daemon_error(upload_reply, result);
        });
    };
    return sink;
}

void Api::history(const Request& req, Reply reply) {
    const std::string range = req.arg("range", "24h");
    if (!History::valid_range(range)) return reply.error(400, "invalid_value");

    const std::int64_t now = wall_ms();
    auto& cached = history_cache_[range];
    if (cached.second.is_null() || now - cached.first > kHistoryTtlMs) {
        auto rows = history_.range(range, now);
        if (!rows) return reply.error(503, "daemon_unavailable");
        cached = {now, std::move(*rows)};
    }
    reply.json(200, cached.second);
}

void Api::export_rows(const Request& req, Reply reply) {
    const std::string range = req.arg("range", "24h");
    if (!History::valid_export(range)) return reply.error(400, "invalid_value");
    auto body = history_.export_rows(range, wall_ms());
    if (!body) return reply.error(503, "daemon_unavailable");
    reply.send(200, std::move(*body), "application/json");
}

void Api::logs(const Request& req, Reply reply) {
    if (opts_.build != "dev") return reply.error(404, "not_found");
    const std::string source = req.arg("source", "all");
    if (source != "all" && source != "sensor" && source != "mqtt" && source != "ota") {
        return reply.error(400, "invalid_value");
    }
    journal_waiters_.emplace_back(source, std::move(reply));
    if (journal_ && journal_->running()) return;

    journal_ = std::make_unique<Process>(loop_);
    journal_entries_.clear();
    journal_->on_output([this](const std::string& line) {
        json entry = json::parse(line, nullptr, false);
        if (!entry.is_object()) return;
        const std::string realtime_us = entry.value("__REALTIME_TIMESTAMP", "0");
        journal_entries_.push_back({{"ts", std::stoll(realtime_us) / 1000},
                                    {"source", source_of(entry)},
                                    {"msg", message_of(entry.value("MESSAGE", json()))}});
    });
    journal_->on_exit([this](const Process::ExitStatus& status) { finish_logs(status.success()); });
    try {
        journal_->start({opts_.journalctl, "-o", "json", "-r", "-n", "500", "-p", "warning", "--no-pager",
                         "-u", "sensornode-telemetryd.service", "-u", "sensornode-otad.service"});
    } catch (const std::exception& e) {
        SN_LOG_ERR("api", "journalctl failed to start: %s", e.what());
        finish_logs(false);
    }
}

void Api::finish_logs(bool journal_ok) {
    auto waiters = std::move(journal_waiters_);
    journal_waiters_.clear();
    for (auto& [source, reply] : waiters) {
        if (!journal_ok) {
            reply.error(503, "daemon_unavailable");
            continue;
        }
        json entries = json::array();
        for (const auto& entry : journal_entries_) {
            if (source != "all" && entry["source"] != source) continue;
            entries.push_back(entry);
            if (entries.size() == kMaxLogEntries) break;
        }
        reply.json(200, {{"entries", std::move(entries)}});
    }
}

} // namespace sensornode::web
