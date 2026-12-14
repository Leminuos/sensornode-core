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

// Translate error.code của daemon thành HTTP status thống nhất
bool busy_error(const std::string& code) {
    return code == "busy" || code == "reboot_pending" || code == "trial_boot" || code == "already_rebooting" ||
           code == "nothing_installed";
}

void send_daemon_error(HttpResponse& response, const DaemonLink::Result& result) {
    if (result.error != WebError::rejected)   response.error(503, "daemon_unavailable");
    else if (busy_error(result.code))         response.error(409, "busy");
    else if (result.code == "invalid_params") response.error(400, "invalid_value");
    else                                      response.error(400, "bad_request");
}

// Trạng thái MQTT theo định dạng web từ section mqtt của telemetryd.
json web_mqtt(const json& section) {
    if (!section.is_object()) return nullptr;
    const json broker = section.value("broker", json());
    return {{"state", section.value("state", json("disabled"))},
            {"host", broker.is_object() ? broker.value("host", json()) : json()},
            {"port", broker.is_object() ? broker.value("port", json()) : json()},
            {"last_publish_ts", section.value("last_publish_ts", json())},
            {"queued", section.value("queued", json())}};
}

/**
 * Section ota của otad theo định dạng web: installed là done, hai state lỗi gộp thành failed
 * kèm failed_in, error chỉ giữ message.
 */
void apply_ota_state(json& ota, const json& section) {
    if (!section.is_object()) return;
    const json state = section.value("state", json("idle"));
    const json error = section.value("error", json());

    json web_state = state;
    json failed_in = nullptr;
    if (state == "installed") {
        web_state = "done";
    } else if (state == "download_failed") {
        web_state = "failed";
        failed_in = "download";
    } else if (state == "install_failed") {
        web_state = "failed";
        failed_in = "install";
    }

    ota["state"]     = web_state;
    ota["percent"]   = section.value("percent", json());
    ota["url"]       = section.value("url", json());
    ota["version"]   = section.value("version", json());
    ota["source"]    = section.value("source", json());
    ota["error"]     = error.is_string() ? error : json();
    ota["failed_in"] = failed_in;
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

Api::Api(HttpServer& http, History& history, Daemons daemons, Options opts)
    : http_(http),
      history_(history),
      d_(daemons),
      opts_(std::move(opts)),
      poll_timer_([this](std::uint64_t) { poll_system(); }),
      ping_timer_([this](std::uint64_t) { emit("ping", {{"ts", wall_ms()}}); }) {
    device_ = SystemInfo::read_device();
    device_["build"]   = opts_.build;
    device_["node"]    = nullptr;
    device_["mac"]     = nullptr;
    device_["boot_ts"] = SystemInfo::boot_time_ms();
    sensors_ = {
        {"sht30", {{"ok", false}, {"last_ok_ts", nullptr}, {"error", nullptr}}},
        {"bh1750", {{"ok", false}, {"last_ok_ts", nullptr}, {"error", nullptr}}}
    };
    network_ = SystemInfo::read_network();
    time_    = SystemInfo::read_time();

    d_.telemetry.on_event([this](const std::string& event, const json& data) { on_telemetry(event, data); });
    d_.settings.on_event([this](const std::string& event, const json& data) { on_settings(event, data); });
    d_.ota.on_event([this](const std::string& event, const json& data) { on_ota(event, data); });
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

void Api::on_telemetry(const std::string& event, const json& data) {
    if (event == "hello") {
        d_.telemetry.call("get_state", json::object(), [this](const DaemonLink::Result& result) {
            if (result.ok()) {
                const json& r = result.result;
                const json node = r.value("node", json());
                if (node.is_object()) {
                    device_["node"] = node.value("id", json());
                    device_["mac"]  = node.value("mac", json());
                }
                const json sampling = r.value("sampling", json());
                if (sampling.is_object()) interval_ms_ = sampling.value("interval_ms", std::int64_t{0});
                mqtt_ = web_mqtt(r.value("mqtt", json()));
                latest_ = r.value("sample", json());
                if (latest_.is_object()) update_last_ok(latest_);
                update_sensors(r.value("sensors", json()));
            }
            emit_state();
        });
    } else if (event == "sample") {
        latest_ = data;
        update_last_ok(latest_);
        emit("sample", latest_);
    } else if (event == "sensors") {
        if (update_sensors(data)) emit("telemetry", web_telemetry());
    } else if (event == "sampling") {
        if (data.is_object()) interval_ms_ = data.value("interval_ms", interval_ms_);
        emit("telemetry", web_telemetry());
    } else if (event == "mqtt") {
        mqtt_ = web_mqtt(data);
        emit("mqtt", mqtt_);
    }
}

// Section sensors của telemetryd theo định dạng web. Trả về true khi trạng thái một cảm biến đổi.
bool Api::update_sensors(const json& section) {
    if (!section.is_object()) return false;
    bool changed = false;
    for (const char* id : {"sht30", "bh1750"}) {
        const json status = section.value(id, json());
        if (!status.is_object()) continue;

        const bool ok = status.value("state", json()) == "active";
        const json error = status.value("error", json());

        json& sensor = sensors_[id];
        if (sensor["ok"] != ok || sensor["error"] != error) changed = true;
        sensor["ok"]    = ok;
        sensor["error"] = error;
    }
    return changed;
}

// Mỗi cảm biến được đại diện bởi một cột trong sample; cột khác null thì cảm biến đọc được lúc đó.
void Api::update_last_ok(const json& sample) {
    static const std::pair<const char*, const char*> kSensors[] = {{"sht30", "temp_c"}, {"bh1750", "lux"}};
    const std::int64_t ts = sample.value("ts", std::int64_t{0});
    for (const auto& [id, column] : kSensors) {
        json& sensor = sensors_[id];
        if (sample.contains(column) && !sample[column].is_null()) {
            sensor["last_ok_ts"] = ts;
        } else if (sensor["last_ok_ts"].is_null()) {
            const std::int64_t last = history_.last_ok(column);
            if (last > 0) sensor["last_ok_ts"] = last;
        }
    }
}

void Api::on_settings(const std::string& event, const json& data) {
    if (event == "hello") {
        d_.settings.call("get_state", {{"sections", {"settings"}}}, [this](const DaemonLink::Result& result) {
            const json section = result.ok() ? result.result.value("settings", json()) : json();
            if (section.is_object()) settings_ = section.value("values", json());
            emit_state();
        });
    } else if (event == "settings" && data.is_object()) {
        const json values = data.value("values", json());
        if (!values.is_object()) return;

        // Event không liệt kê key vừa đổi nên tự so với bản đang giữ.
        json keys = json::array();
        for (const auto& [key, value] : values.items()) {
            const char* web = web_key(key);
            if (web && (!settings_.is_object() || settings_.value(key, json()) != value)) keys.push_back(web);
        }
        settings_ = values;
        if (!keys.empty()) {
            emit("settings", {{"settings", web_settings()}, {"changed", keys}, {"source", data.value("source", json())}});
        }
    }
}

// ota_ giữ trạng thái OTA theo định dạng gửi cho web.
void Api::on_ota(const std::string& event, const json& data) {
    if (event == "hello") {
        load_ota_status();
        return;
    }
    if (event == "system") {
        if (data.is_object()) system_ = data;
        emit("ota", ota_event());
        return;
    }

    if (!ota_.is_object()) ota_ = json::object();

    if (event == "ota") {
        const json before = ota_.value("state", json());
        apply_ota_state(ota_, data);
        // active_slot và ustate đổi khi cài xong hoặc bắt đầu reboot, nên hỏi lại system.
        if (ota_.value("state", json()) != before) refresh_system();
        else emit("ota", ota_event());
    } else if (event == "manifest") {
        ota_["available"] = data;
        emit("ota", ota_event());
    } else if (event == "rollback") {
        ota_["rolled_back"] = data.is_object() ? data.value("version", json()) : json();
        emit("ota", ota_event());
    }
}

// Lấy toàn bộ trạng thái otad khi vừa kết nối.
void Api::load_ota_status() {
    d_.ota.call("get_state", json::object(), [this](const DaemonLink::Result& result) {
        if (result.ok()) {
            const json& r = result.result;
            ota_ = json::object();
            apply_ota_state(ota_, r.value("ota", json()));
            ota_["available"] = r.value("manifest", json());
            const json rollback = r.value("rollback", json());
            ota_["rolled_back"] = rollback.is_object() ? rollback.value("version", json()) : json();
            system_ = r.value("system", system_);
        }
        emit_state();
    });
}

void Api::publish_network(json net) {
    if (net == network_) return;
    network_ = std::move(net);
    emit("network", network_);
}

void Api::refresh_system() {
    d_.ota.call("get_state", {{"sections", {"system"}}}, [this](const DaemonLink::Result& result) {
        if (result.ok()) system_ = result.result.value("system", system_);
        emit("ota", ota_event());
    });
}

// Mỗi 5 s đọc trạng thái mạng và giờ. 
void Api::poll_system() {
    json net = SystemInfo::read_network();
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
    json now_time = SystemInfo::read_time();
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

    http_.route("GET", "/api/state", [this](const HttpRequest&, HttpResponse response) { response.json(200, state()); });
    http_.route("GET", "/api/history", [this](const HttpRequest& req, HttpResponse response) { history(req, std::move(response)); });
    http_.route("GET", "/api/export", [this](const HttpRequest& req, HttpResponse response) { export_rows(req, std::move(response)); });
    http_.route("GET", "/api/logs", [this](const HttpRequest& req, HttpResponse response) { logs(req, std::move(response)); });
    http_.route("GET", "/api/system", [this](const HttpRequest&, HttpResponse response) {
        json resources = SystemInfo::read_resources();
        resources["uptime_s"] = (wall_ms() - SystemInfo::boot_time_ms()) / 1000;
        resources["kernel"]   = device_["kernel"];
        response.json(200, resources);
    });

    http_.route("PUT", "/api/settings", [this](const HttpRequest& req, HttpResponse response) {
        put_settings(req, std::move(response));
    });
    http_.route("POST", "/api/settings/reset", [this](const HttpRequest&, HttpResponse response) {
        reset_settings(std::move(response));
    });

    // otad luôn giữ manifest mới nhất khi đang nối broker, nên chỉ cần đọc manifest kèm trạng thái MQTT.
    http_.route("POST", "/api/ota/check", [this](const HttpRequest&, HttpResponse response) {
        const json params = {{"sections", {"manifest", "mqtt"}}};
        d_.ota.call("get_state", params, [this, response](const DaemonLink::Result& result) mutable {
            const char* outcome = "failed";
            const json mqtt = result.ok() ? result.result.value("mqtt", json()) : json();
            if (mqtt.is_object() && mqtt.value("state", json()) == "connected") {
                outcome = result.result.value("manifest", json()).is_null() ? "latest" : "available";
            }
            response.json(200, {{"result", outcome}, {"at", wall_ms()}});
        });
    });
    http_.route("POST", "/api/ota/install", [this](const HttpRequest& req, HttpResponse response) {
        const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        if (!body.is_object()) return response.error(400, "bad_request");
        json params = json::object();
        if (body.contains("url")) {
            if (!body["url"].is_string()) return response.error(400, "bad_request");
            params["url"] = body["url"];
        }
        ota_command("install", std::move(params), std::move(response));
    });
    http_.route("POST", "/api/ota/reboot", [this](const HttpRequest&, HttpResponse response) {
        ota_command("reboot", json::object(), std::move(response));
    });
    http_.route("POST", "/api/ota/rollback/dismiss", [this](const HttpRequest&, HttpResponse response) {
        ota_command("dismiss_rollback", json::object(), std::move(response));
    });
    http_.route("POST", "/api/system/restart", [this](const HttpRequest&, HttpResponse response) { restart(std::move(response)); });

    http_.route("PUT", "/api/mqtt", [this](const HttpRequest& req, HttpResponse response) { put_mqtt(req, std::move(response)); });
    http_.upload("/api/ota/upload", [this](const HttpRequest& req, HttpResponse& response) { return open_upload(req, response); });

    http_.route("POST", "/api/wifi/scan", [this](const HttpRequest&, HttpResponse response) {
        if (!network_["wifi"].is_object()) return response.error(404, "not_found");
        d_.wifi.scan([this, response](const json& result, WebError error) mutable { send_wifi_result(response, result, error); });
    });
    http_.route("POST", "/api/wifi/connect", [this](const HttpRequest& req, HttpResponse response) {
        if (!network_["wifi"].is_object()) return response.error(404, "not_found");
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("ssid") || !body["ssid"].is_string() ||
            (body.contains("psk") && !body["psk"].is_string()) ||
            (body.contains("hidden") && !body["hidden"].is_boolean())) {
            return response.error(400, "bad_request");
        }
        d_.wifi.connect(body["ssid"].get<std::string>(), body.value("psk", ""), body.value("hidden", false),
                        [this, response](const json& result, WebError error) mutable {
            send_wifi_result(response, result, error);
        });
    });
    http_.route("POST", "/api/wifi/forget", [this](const HttpRequest&, HttpResponse response) {
        if (!network_["wifi"].is_object()) return response.error(404, "not_found");
        d_.wifi.forget([this, response](const json& result, WebError error) mutable { send_wifi_result(response, result, error); });
    });
}

void Api::put_settings(const HttpRequest& req, HttpResponse response) {
    const json body = json::parse(req.body, nullptr, false);
    if (!body.is_object() || body.empty()) return response.error(400, "bad_request");

    std::vector<std::pair<std::string, json>> sets;
    std::int64_t interval_s = 0;
    for (const auto& [web, value] : body.items()) {
        if (web == "interval_s") {
            if (!value.is_number_integer()) return response.error(400, "invalid_value");
            interval_s = value.get<std::int64_t>();
            if (interval_s != 5 && interval_s != 10 && interval_s != 30 && interval_s != 60) {
                return response.error(400, "invalid_value");
            }
            continue;
        }
        const char* core = core_key(web);
        // Độ sáng chỉ đổi trên màn hình thiết bị.
        if (!core || web == "brightness") return response.error(400, "bad_request");
        json core_value = web == "dim" ? dim_to_core(value) : value;
        if (core_value.is_null()) return response.error(400, "invalid_value");
        sets.emplace_back(core, std::move(core_value));
    }

    // Chạy tuần tự: chu kỳ đo trước (telemetryd phải nhận thì mới lưu), rồi tới từng key.
    struct Job {
        std::vector<std::pair<std::string, json>> sets;
        std::size_t next = 0;
        HttpResponse response;
        std::function<void()> step;
    };
    auto job = std::make_shared<Job>(Job{std::move(sets), 0, std::move(response), {}});
    std::weak_ptr<Job> weak = job;
    job->step = [this, weak]() {
        auto running = weak.lock();
        if (!running) return;
        if (running->next == running->sets.size()) {
            running->response.json(200, {{"settings", web_settings()}});
            running->step = nullptr;
            return;
        }
        const auto& [key, value] = running->sets[running->next];
        d_.settings.call("set", {{"key", key}, {"value", value}, {"source", "web"}},
                         [this, running, key = key, value = value](const DaemonLink::Result& result) {
            if (!result.ok()) {
                send_daemon_error(running->response, result);
                running->step = nullptr;
                return;
            }
            if (settings_.is_object()) settings_[key] = value;
            ++running->next;
            running->step();
        });
    };

    if (interval_s == 0) return job->step();

    d_.telemetry.call("set_interval", {{"interval_ms", interval_s * 1000}},
                      [this, job, interval_s](const DaemonLink::Result& result) {
        if (!result.ok()) {
            SN_LOG_WARN("api", "set_interval failed: %s", result.describe());
            job->response.error(503, result.error == WebError::unavailable ? "daemon_unavailable" : "telemetry_timeout");
            job->step = nullptr;
            return;
        }
        interval_ms_ = interval_s * 1000;
        job->sets.insert(job->sets.begin(), {"sampling_period_s", interval_s});
        job->step();
    }, kIntervalWait);
}

// Đưa settings về mặc định, rồi báo telemetryd áp dụng chu kỳ đo mặc định ngay.
void Api::reset_settings(HttpResponse response) {
    d_.settings.call("reset", {{"source", "web"}}, [this, response](const DaemonLink::Result& result) mutable {
        if (!result.ok()) {
            if (result.error != WebError::rejected) return response.error(503, "daemon_unavailable");
            return response.error(500, "save_failed");
        }
        settings_ = result.result.value("values", settings_);
        // settingsd chỉ lưu sampling_period_s, telemetryd cần được báo để đổi chu kỳ ngay.
        const json period = settings_.value("sampling_period_s", json());
        if (period.is_number_integer()) {
            d_.telemetry.call("set_interval", {{"interval_ms", period.get<std::int64_t>() * 1000}},
                              [](const DaemonLink::Result& interval_result) {
                if (!interval_result.ok()) {
                    SN_LOG_WARN("api", "set_interval after reset failed: %s", interval_result.describe());
                }
            });
        }
        response.json(200, {{"settings", web_settings()}});
    });
}

void Api::ota_command(const std::string& method, json params, HttpResponse response, std::chrono::milliseconds timeout) {
    d_.ota.call(method, std::move(params), [response](const DaemonLink::Result& result) mutable {
        if (result.ok()) response.json(200, json::object());
        else if (result.code == "invalid_params") response.error(400, "bad_request");
        else send_daemon_error(response, result);
    }, timeout);
}

void Api::restart(HttpResponse response) {
    const std::string ota_state = ota_.is_object() ? ota_.value("state", "") : std::string();
    if (ota_state == "downloading" || ota_state == "installing") return response.error(409, "busy");
    SN_LOG_NOTICE("api", "restart requested from web");
    d_.power.call("reboot", json::object(), [response](const DaemonLink::Result& result) mutable {
        if (result.ok()) response.json(200, json::object());
        else if (result.code == "reboot_failed") response.error(500, "reboot_failed");
        else send_daemon_error(response, result);
    }, 30s);
}

void Api::send_wifi_result(HttpResponse response, const json& result, WebError error) {
    switch (error) {
    case WebError::none:
        response.json(200, result.is_null() ? json::object() : result);
        poll_system();
        return;
    case WebError::unavailable:   return response.error(503, "daemon_unavailable");
    case WebError::busy:          return response.error(409, "busy");
    case WebError::timeout:       return response.error(504, "timeout");
    case WebError::auth_failed:   return response.error(400, "auth_failed");
    case WebError::rejected:
    case WebError::invalid_value: return response.error(400, "invalid_value");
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

void Api::put_mqtt(const HttpRequest& req, HttpResponse response) {
    std::string host;
    int port = 0;
    if (!parse_broker(req.body, host, port)) return response.error(400, "invalid_value");

    // settingsd phát event settings, telemetryd và otad tự chuyển sang broker mới.
    d_.settings.call("set", {{"key", "mqtt_host"}, {"value", host}, {"source", "web"}},
                     [this, response, port](const DaemonLink::Result& host_result) mutable {
        if (!host_result.ok()) return send_daemon_error(response, host_result);
        d_.settings.call("set", {{"key", "mqtt_port"}, {"value", port}, {"source", "web"}},
                         [response](const DaemonLink::Result& port_result) mutable {
            if (!port_result.ok()) return send_daemon_error(response, port_result);
            response.json(200, json::object());
        });
    });
}

std::unique_ptr<UploadSink> Api::open_upload(const HttpRequest& req, HttpResponse& response) {
    const std::string ota_state = ota_.is_object() ? ota_.value("state", "") : std::string();
    if (!d_.ota.up()) {
        response.error(503, "daemon_unavailable");
        return nullptr;
    }
    if (uploading_ || ota_state == "downloading" || ota_state == "installing" || ota_state == "done" ||
        ota_state == "rebooting") {
        response.error(409, "busy");
        return nullptr;
    }
    if (req.content_length <= 0 || req.content_length > kMaxUpload) {
        response.error(400, "invalid_file");
        return nullptr;
    }
    struct statvfs fs{};
    if (::statvfs(opts_.upload_dir.c_str(), &fs) == 0 &&
        static_cast<std::int64_t>(fs.f_bavail) * static_cast<std::int64_t>(fs.f_frsize) < req.content_length + kUploadReserve) {
        response.error(507, "no_space");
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
        response.error(500, "upload_failed");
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
    sink->finish = [this, file](HttpResponse upload_response) {
        uploading_ = false;
        if (file->size != file->expected || ::fsync(file->fd) != 0) {
            file->discard();
            return upload_response.error(400, "invalid_file");
        }
        ::close(file->fd);
        file->fd = -1;
        const std::string version = swu_version(file->head);
        if (version.empty()) {
            file->discard();
            return upload_response.error(400, "invalid_file");
        }
        SN_LOG_NOTICE("api", "upload finished size=%lld version=%s", static_cast<long long>(file->size),
                      version.c_str());
        json params = {{"file", file->path}};
        if (valid_version(version)) params["version"] = version;
        d_.ota.call("install", std::move(params), [file, upload_response](const DaemonLink::Result& result) mutable {
            if (result.ok()) return upload_response.json(200, json::object());
            file->discard();
            if (result.code == "invalid_params") upload_response.error(400, "invalid_file");
            else send_daemon_error(upload_response, result);
        });
    };
    return sink;
}

void Api::history(const HttpRequest& req, HttpResponse response) {
    const std::string range = req.query_value("range", "24h");
    if (!History::valid_range(range)) return response.error(400, "invalid_value");

    const std::int64_t now = wall_ms();
    auto& cached = history_cache_[range];
    if (cached.second.is_null() || now - cached.first > kHistoryTtlMs) {
        json rows = history_.range(range, now);
        if (rows.is_null()) return response.error(503, "daemon_unavailable");
        cached = {now, std::move(rows)};
    }
    response.json(200, cached.second);
}

void Api::export_rows(const HttpRequest& req, HttpResponse response) {
    const std::string range = req.query_value("range", "24h");
    if (!History::valid_export(range)) return response.error(400, "invalid_value");
    std::string body = history_.export_rows(range, wall_ms());
    if (body.empty()) return response.error(503, "daemon_unavailable");
    response.send(200, std::move(body), "application/json");
}

void Api::logs(const HttpRequest& req, HttpResponse response) {
    if (opts_.build != "dev") return response.error(404, "not_found");
    const std::string source = req.query_value("source", "all");
    if (source != "all" && source != "sensor" && source != "mqtt" && source != "ota") {
        return response.error(400, "invalid_value");
    }
    journal_waiters_.emplace_back(source, std::move(response));
    if (journal_ && journal_->running()) return;

    journal_ = std::make_unique<Process>();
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
        journal_->start({"journalctl", "-o", "json", "-r", "-n", "500", "-p", "warning", "--no-pager",
                         "-u", "sensornode-telemetryd.service", "-u", "sensornode-otad.service"});
    } catch (const std::exception& e) {
        SN_LOG_ERR("api", "journalctl failed to start: %s", e.what());
        finish_logs(false);
    }
}

void Api::finish_logs(bool journal_ok) {
    auto waiters = std::move(journal_waiters_);
    journal_waiters_.clear();
    for (auto& [source, response] : waiters) {
        if (!journal_ok) {
            response.error(503, "daemon_unavailable");
            continue;
        }
        json entries = json::array();
        for (const auto& entry : journal_entries_) {
            if (source != "all" && entry["source"] != source) continue;
            entries.push_back(entry);
            if (entries.size() == kMaxLogEntries) break;
        }
        response.json(200, {{"entries", std::move(entries)}});
    }
}

} // namespace sensornode::web
