#include "webd/wifi.h"

#include "common/core/log.h"
#include "common/ipc/socket_paths.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <vector>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kScanWait    = 10s; // chờ CTRL-EVENT-SCAN-RESULTS tối đa 10 s
constexpr auto kConnectWait = 25s; // chờ kết nối tối đa 25 s

// Hàm tách chuỗi theo ký tự phân cách
std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::string part;
    std::istringstream in(text);
    while (std::getline(in, part, separator)) parts.push_back(part);
    return parts;
}

/* Hàm parse reply mỗi dòng dạng key=value thành std::map
 * Ví dụ:
 *   wpa_state=COMPLETED -> fields["wpa_state"] = "COMPLETED"
 *   ssid=HomeWifi       -> fields["ssid"]      = "HomeWifi"
 *   id=0                -> fields["id"]        = "0"
 */
std::map<std::string, std::string> key_values(const std::string& reply) {
    std::map<std::string, std::string> fields;
    for (const auto& line : split(reply, '\n')) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) fields[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return fields;
}

/* Hàm chuyển SSID từ dạng escape của wpa_supplicant về chuỗi byte thật
 * Ví dụ:
 * + "Nha\x20Pei"  -> "Nha Pei"
 * + "Caf\xc3\xa9" -> "Café"     (UTF-8)
 * + "a\\b"        -> "a\b"
 */
std::string decode_ssid(const std::string& escaped) {
    std::string out;
    for (std::size_t i = 0; i < escaped.size(); ++i) {
        if (escaped[i] != '\\' || i + 1 >= escaped.size()) {
            out += escaped[i];
            continue;
        }
        const char code = escaped[++i];
        switch (code) {
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'e': out += '\033'; break;
        case 'x':
            if (i + 2 < escaped.size()) {
                out += static_cast<char>(std::strtol(escaped.substr(i + 1, 2).c_str(), nullptr, 16));
                i += 2;
            }
            break;
        default: out += code; break;
        }
    }
    return out;
}

// Hàm mã hoá SSID thành chuỗi hex. Ví dụ "Home" -> "486f6d65".
std::string hex(const std::string& bytes) {
    std::string out;
    char buf[3];
    for (const unsigned char byte : bytes) {
        std::snprintf(buf, sizeof buf, "%02x", byte);
        out += buf;
    }
    return out;
}

/* Hàm trả chuỗi bảo mật từ cờ flags trong SCAN_RESULTS.
 * Hàm trả về chuỗi rỗng cho mạng không hỗ trợ và mạng đó bị ẩn khỏi danh sách.
 */
std::string security_of(const std::string& flags) {
    const bool sae = flags.find("SAE") != std::string::npos;
    const bool psk = flags.find("PSK") != std::string::npos;
    if (flags.find("EAP") != std::string::npos || flags.find("WEP") != std::string::npos) return {};
    if (sae && psk) return "WPA2/WPA3";
    if (sae) return "WPA3";
    if (psk) return "WPA2";
    return "open";
}

/* Hàm trả chuỗi bảo mật thực sự được dùng của kết nối hiện tại,
 * chuỗi này được lấy từ trường key_mgmt trong STATUS 
 */
std::string security_of_key_mgmt(const std::string& key_mgmt) {
    if (key_mgmt == "SAE") return "WPA3";
    if (key_mgmt == "WPA2-PSK" || key_mgmt == "WPA2-PSK-SHA256") return "WPA2";
    if (key_mgmt == "WPA-PSK") return "WPA";
    if (key_mgmt == "NONE") return "Open";
    return key_mgmt;
}

// Hàm kiểm tra mật khẩu WPA theo chuẩn 802.11i
bool valid_psk(const std::string& psk) {
    return psk.size() >= 8 && psk.size() <= 63 &&
           std::all_of(psk.begin(), psk.end(), [](unsigned char ch) { return ch >= 0x20 && ch < 0x7f; });
}

// Lệnh thành công khi wpa_supplicant trả lời và reply bắt đầu bằng OK.
bool command_ok(bool replied, const std::string& reply) {
    return replied && reply.rfind("OK", 0) == 0;
}

bool starts_with(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

// Cho các lệnh mà kết quả không ảnh hưởng tới bước sau.
void ignore_reply(bool, const std::string&) {}

/* Reply của SCAN_RESULTS có dạng:
 *  bssid / frequency / signal level / flags / ssid
 *  aa:bb:cc:dd:ee:01   2437    -48 [WPA2-PSK-CCMP][ESS]    HomeWifi
 *  aa:bb:cc:dd:ee:02   5180    -60 [WPA2-PSK-CCMP][ESS]    HomeWifi
 *  11:22:33:44:55:66   2412    -75 [ESS]   CafeFree
 *  77:88:99:aa:bb:cc   2462    -70 [WPA2-EAP-CCMP][ESS]    Corp
 *
 * Mỗi SSID chỉ giữ AP có sóng mạnh nhất, danh sách xếp theo sóng giảm dần.
 */
json parse_scan_results(const std::string& reply, const std::string& current_ssid) {
    std::map<std::string, json> strongest;
    const auto lines = split(reply, '\n');

    for (std::size_t i = 1; i < lines.size(); ++i) {    // bỏ dòng tiêu đề
        const auto columns = split(lines[i], '\t');
        if (columns.size() < 5 || columns[4].empty()) continue;     // SSID ẩn

        const std::string security = security_of(columns[3]);
        if (security.empty()) continue;                             // WEP/EAP: không hỗ trợ

        const std::string ssid   = decode_ssid(columns[4]);
        const int         signal = std::atoi(columns[2].c_str());
        const auto        it     = strongest.find(ssid);
        if (it != strongest.end() && it->second["signal_dbm"].get<int>() >= signal) continue;

        strongest[ssid] = {
            {"ssid",       ssid},
            {"signal_dbm", signal},
            {"security",   security},
            {"current",    !current_ssid.empty() && ssid == current_ssid},
        };
    }

    json networks = json::array();
    for (auto& [ssid, network] : strongest) networks.push_back(std::move(network));
    std::sort(networks.begin(), networks.end(), [](const json& lhs, const json& rhs) {
        return lhs["signal_dbm"].get<int>() > rhs["signal_dbm"].get<int>();
    });
    return networks;
}

/* Reply của LIST_NETWORKS:
 *   network id / ssid / bssid / flags
 *   0    HomeWifi    any	[CURRENT]
 *   1    Office      any	[DISABLED]
 *
 * Trả về id của network có SSID này, -1 nếu chưa có.
 */
int find_network_id(const std::string& reply, const std::string& ssid) {
    int id = -1;
    const auto lines = split(reply, '\n');
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const auto columns = split(lines[i], '\t');
        if (columns.size() >= 2 && decode_ssid(columns[1]) == ssid) {
            id = std::atoi(columns[0].c_str());
        }
    }
    return id;
}

} // namespace

Wifi::Wifi()
    : wpa_(run_dir()),
      timeout_timer_([this](std::uint64_t) { on_timeout(); }) {
    wpa_.set_event_handler([this](const std::string& event) { on_event(event); });
}

const char* Wifi::state_name(State state) {
    switch (state) {
    case State::idle:              return "idle";
    case State::scanning:          return "scanning";
    case State::reading_scan:      return "reading_scan";
    case State::finding_network:   return "finding_network";
    case State::adding_network:    return "adding_network";
    case State::configuring:       return "configuring";
    case State::selecting:         return "selecting";
    case State::waiting_connected: return "waiting_connected";
    case State::saving:            return "saving";
    case State::restoring:         return "restoring";
    case State::forgetting:        return "forgetting";
    }
    return "?";
}

bool Wifi::begin(ResultHandler& on_result) {
    if (state_ != State::idle) {
        on_result(nullptr, WebError::busy);
        return false;
    }

    if (!wpa_.connected()) {
        on_result(nullptr, WebError::unavailable);
        return false;
    }

    on_result_ = std::move(on_result);
    return true;
}

void Wifi::enter(State next) {
    SN_LOG_DEBUG("wpa", "state %s -> %s", state_name(state_), state_name(next));
    timeout_timer_.stop();
    state_ = next;
}

void Wifi::finish(const json& result, WebError error) {
    enter(State::idle);

    auto on_result = std::move(on_result_);
    on_result_ = nullptr;
    if (on_result) on_result(result, error);
}

void Wifi::on_event(const std::string& event) {
    SN_LOG_DEBUG("wpa", "event %s", event.c_str());

    switch (state_) {
    case State::scanning:
        if (starts_with(event, "CTRL-EVENT-SCAN-RESULTS")) read_scan_results();
        break;

    case State::waiting_connected:
        if (starts_with(event, "CTRL-EVENT-CONNECTED")) {
            save_config();
        }
        else if (starts_with(event, "CTRL-EVENT-SSID-TEMP-DISABLED")) {
            if (event.find("reason=WRONG_KEY") != std::string::npos) {
                restore(WebError::auth_failed);
            }
        }
        break;

    default:
        break;
    }
}

void Wifi::on_timeout() {
    switch (state_) {
    case State::scanning:
        read_scan_results();
        break;

    case State::waiting_connected:
        restore(WebError::timeout);
        break;

    default:
        break;
    }
}

/**
 * Lấy trạng thái WiFi hiện tại
 */
void Wifi::status(StatusHandler on_status) {
    wpa_.request("STATUS", [this, on_status](bool replied, const std::string& reply) {
        if (!replied) return on_status(nullptr);

        const auto fields    = key_values(reply);
        const auto state     = fields.find("wpa_state");
        const bool connected = state != fields.end() && state->second == "COMPLETED";

        json wifi = {
            {"connected",  connected},
            {"ssid",       nullptr},
            {"signal_dbm", nullptr},
            {"security",   nullptr},
        };
        if (!connected) {
            current_ssid_.clear();
            return on_status(wifi);
        }

        current_ssid_ = fields.count("ssid") ? decode_ssid(fields.at("ssid")) : std::string();
        wifi["ssid"]  = current_ssid_;
        if (fields.count("key_mgmt")) wifi["security"] = security_of_key_mgmt(fields.at("key_mgmt"));

        wpa_.request("SIGNAL_POLL", [on_status, wifi](bool signal_replied, const std::string& signal_reply) mutable {
            const auto signal = key_values(signal_reply);
            if (signal_replied && signal.count("RSSI")) wifi["signal_dbm"] = std::atoi(signal.at("RSSI").c_str());
            on_status(wifi);
        });
    });
}

/* ---------------------------------------------------------------------------------------------
 * Scan: scanning -> reading_scan -> idle
 * ------------------------------------------------------------------------------------------- */

void Wifi::scan(ResultHandler on_result) {
    if (!begin(on_result)) return;
    enter(State::scanning);
    timeout_timer_.start_oneshot(kScanWait);

    wpa_.request("SCAN", [this](bool replied, const std::string& reply) {
        if (state_ != State::scanning) return;      // event kết quả đã tới trước reply
        if (!replied) return finish(nullptr, WebError::unavailable);

        // FAIL-BUSY: đang có lượt quét khác, chờ event của lượt đó.
        if (!starts_with(reply, "OK") && !starts_with(reply, "FAIL-BUSY")) {
            SN_LOG_WARN("wpa", "scan refused: %s", reply.c_str());
            read_scan_results();
        }
    });
}

void Wifi::read_scan_results() {
    enter(State::reading_scan);

    wpa_.request("SCAN_RESULTS", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);
        finish({{"networks", parse_scan_results(reply, current_ssid_)}});
    });
}

/* ---------------------------------------------------------------------------------------------
 * Connect: finding_network -> [adding_network] -> configuring -> selecting -> waiting_connected
 *          -> saving (thành công) hoặc restoring (thất bại) -> idle
 * ------------------------------------------------------------------------------------------- */

void Wifi::connect(const std::string& ssid, const std::string& psk, bool hidden, ResultHandler on_result) {
    if (ssid.empty() || ssid.size() > 32 || (!psk.empty() && !valid_psk(psk))) {
        return on_result(nullptr, WebError::invalid_value);
    }
    if (!begin(on_result)) return;

    target_        = Target{};
    target_.ssid   = ssid;
    target_.psk    = psk;
    target_.hidden = hidden;
    SN_LOG_NOTICE("wpa", "connect requested ssid=%s", log::quote(ssid).c_str());

    find_network();
}

// SSID đã có trong cấu hình thì dùng lại id đó để cập nhật mật khẩu, thay vì tạo bản trùng.
void Wifi::find_network() {
    enter(State::finding_network);

    wpa_.request("LIST_NETWORKS", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);

        const int id = find_network_id(reply, target_.ssid);
        if (id < 0) return add_network();

        target_.id = id;
        configure();
    });
}

void Wifi::add_network() {
    enter(State::adding_network);

    wpa_.request("ADD_NETWORK", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);
        if (reply.empty() || !std::isdigit(static_cast<unsigned char>(reply.front()))) {
            return finish(nullptr, WebError::invalid_value);
        }

        target_.id    = std::atoi(reply.c_str());
        target_.added = true;
        configure();
    });
}

void Wifi::configure() {
    enter(State::configuring);

    const std::string set_network = "SET_NETWORK " + std::to_string(target_.id) + " ";
    target_.settings = {
        set_network + "ssid " + hex(target_.ssid),
        set_network + "scan_ssid " + (target_.hidden ? "1" : "0"),
    };
    
    if (target_.psk.empty()) {
        target_.settings.push_back(set_network + "key_mgmt NONE");
    } else {
        target_.settings.push_back(set_network + "key_mgmt WPA-PSK");
        target_.settings.push_back(set_network + "psk \"" + target_.psk + "\"");
    }

    send_next_setting();
}

// Gửi lần lượt từng lệnh SET_NETWORK, lệnh nào lỗi thì dừng và khôi phục.
void Wifi::send_next_setting() {
    if (target_.settings.empty()) return select();

    const std::string command = target_.settings.front();
    target_.settings.erase(target_.settings.begin());

    wpa_.request(command, [this](bool replied, const std::string& reply) {
        if (!command_ok(replied, reply)) return restore(WebError::invalid_value);
        send_next_setting();
    });
}

void Wifi::select() {
    enter(State::selecting);

    wpa_.request("SELECT_NETWORK " + std::to_string(target_.id), [this](bool replied, const std::string& reply) {
        if (!command_ok(replied, reply)) {
            return restore(replied ? WebError::invalid_value : WebError::unavailable);
        }
        wait_connected();
    });
}

// Kết quả đến qua on_event() hoặc on_timeout().
void Wifi::wait_connected() {
    enter(State::waiting_connected);
    timeout_timer_.start_oneshot(kConnectWait);
}

void Wifi::save_config() {
    enter(State::saving);
    SN_LOG_NOTICE("wpa", "connected id=%d", target_.id);

    // SELECT_NETWORK tắt các network khác, bật lại để còn mạng dự phòng.
    wpa_.request("ENABLE_NETWORK all", ignore_reply);
    wpa_.request("SAVE_CONFIG", [this](bool replied, const std::string& reply) {
        if (!command_ok(replied, reply)) SN_LOG_WARN("wpa", "save config failed: %s", reply.c_str());
        finish();
    });
}

// Connect thất bại: gỡ network vừa thêm và quay lại các mạng đã lưu.
void Wifi::restore(WebError error) {
    enter(State::restoring);
    SN_LOG_WARN("wpa", "connect failed: %s id=%d", error_name(error), target_.id);

    if (target_.added) wpa_.request("REMOVE_NETWORK " + std::to_string(target_.id), ignore_reply);
    wpa_.request("ENABLE_NETWORK all", ignore_reply);
    wpa_.request("REASSOCIATE", [this, error](bool, const std::string&) { finish(nullptr, error); });
}

/* ---------------------------------------------------------------------------------------------
 * Forget: forgetting -> idle
 * ------------------------------------------------------------------------------------------- */

void Wifi::forget(ResultHandler on_result) {
    if (!begin(on_result)) return;
    enter(State::forgetting);

    wpa_.request("STATUS", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);

        const auto fields = key_values(reply);
        if (!fields.count("id")) return finish();      // không kết nối mạng nào

        const std::string ssid = fields.count("ssid") ? log::quote(fields.at("ssid")) : "?";
        SN_LOG_NOTICE("wpa", "forget id=%s ssid=%s", fields.at("id").c_str(), ssid.c_str());
        remove_network(fields.at("id"));
    });
}

void Wifi::remove_network(const std::string& id) {
    wpa_.request("REMOVE_NETWORK " + id, [this](bool replied, const std::string& reply) {
        if (!command_ok(replied, reply)) {
            return finish(nullptr, replied ? WebError::invalid_value : WebError::unavailable);
        }
        wpa_.request("SAVE_CONFIG", [this](bool, const std::string&) { finish(); });
    });
}

} // namespace sensornode::web
