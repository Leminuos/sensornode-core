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

} // namespace

// wpa_supplicant gửi phản hồi tới socket của webd, nên socket không được nằm trong PrivateTmp.
Wifi::Wifi()
    : wpa_("/run/wpa_supplicant/wlan0", run_dir()),
      wait_timer_([this](std::uint64_t) {
          auto handler = std::move(wait_handler_);
          stop_wait();
          if (handler) handler(""); // timeout: gọi callback với sự kiện rỗng
      }) {
    wpa_.on_event([this](const std::string& event) {
        SN_LOG_DEBUG("wpa", "event %s", event.c_str());
        if (wait_matcher_ && wait_matcher_(event)) {
            auto handler = std::move(wait_handler_);
            stop_wait();
            handler(event); // gọi callback với sự kiện
        }
    });
}

/* Bắt đầu chờ sự kiện
 * + matcher: hàm điều kiện nhận chuỗi sự kiện, trả true nếu đó là sự kiện cần.
 */
void Wifi::wait_event(EventMatcher matcher, std::chrono::milliseconds timeout, EventHandler on_event) {
    wait_matcher_ = std::move(matcher);
    wait_handler_ = std::move(on_event);
    wait_timer_.start_oneshot(timeout);
}

// Huỷ chờ sự kiện
void Wifi::stop_wait() {
    wait_timer_.stop();
    wait_matcher_ = nullptr;
    wait_handler_ = nullptr;
}

// Kết thúc thao tác hiện tại
void Wifi::finish(const json& result, WebError error) {
    busy_ = false;
    connect_ = ConnectJob{};    // không giữ mật khẩu trong bộ nhớ sau khi xong
    auto on_result = std::move(on_result_);
    on_result_ = nullptr;
    if (on_result) on_result(result, error);
}

// Hàm lấy trạng thái WiFi hiện tại 
void Wifi::status(StatusHandler on_status) {
    wpa_.request("STATUS", [this, on_status](bool replied, const std::string& reply) {
        if (!replied) return on_status(nullptr);
        const auto fields = key_values(reply);
        const auto state = fields.find("wpa_state");
        const bool connected = state != fields.end() && state->second == "COMPLETED";
        json wifi = {{"connected", connected}, {"ssid", nullptr}, {"signal_dbm", nullptr}, {"security", nullptr}};
        if (!connected) {
            current_ssid_.clear();
            return on_status(wifi);
        }
        current_ssid_ = fields.count("ssid") ? decode_ssid(fields.at("ssid")) : std::string();
        wifi["ssid"]     = current_ssid_;
        wifi["security"] = fields.count("key_mgmt") ? json(security_of_key_mgmt(fields.at("key_mgmt"))) : json(nullptr);
        wpa_.request("SIGNAL_POLL", [on_status, wifi](bool signal_replied, const std::string& signal_reply) mutable {
            const auto signal = key_values(signal_reply);
            if (signal_replied && signal.count("RSSI")) wifi["signal_dbm"] = std::atoi(signal.at("RSSI").c_str());
            on_status(wifi);
        });
    });
}

// Quét các mạng WiFi xung quanh và trả về danh sách mạng
void Wifi::scan(ResultHandler on_result) {
    if (busy_) return on_result(nullptr, WebError::busy);
    if (!wpa_.up()) return on_result(nullptr, WebError::unavailable);
    busy_ = true;
    on_result_ = std::move(on_result);
    wpa_.request("SCAN", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);
        // FAIL-BUSY: đang có lượt quét khác, chờ kết quả của lượt đó.
        if (reply.rfind("OK", 0) != 0 && reply.rfind("FAIL-BUSY", 0) != 0) {
            SN_LOG_WARN("wpa", "scan refused: %s", reply.c_str());
            return read_scan_results();
        }
        wait_event([](const std::string& event) { return event.rfind("CTRL-EVENT-SCAN-RESULTS", 0) == 0; },
                   kScanWait, [this](const std::string&) { read_scan_results(); });
    });
}

// Đọc và xử lý kết quả sau khi scan
void Wifi::read_scan_results() {
    /* Reply của SCAN_RESULTS có dạng:
     *  bssid / frequency / signal level / flags / ssid
     *  aa:bb:cc:dd:ee:01   2437    -48 [WPA2-PSK-CCMP][ESS]    HomeWifi
     *  aa:bb:cc:dd:ee:02   5180    -60 [WPA2-PSK-CCMP][ESS]    HomeWifi
     *  11:22:33:44:55:66   2412    -75 [ESS]   CafeFree
     *  77:88:99:aa:bb:cc   2462    -70 [WPA2-EAP-CCMP][ESS]    Corp
     */
    wpa_.request("SCAN_RESULTS", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);
        std::map<std::string, json> strongest;   // mỗi SSID giữ AP có sóng mạnh nhất
        const auto lines = split(reply, '\n');
        
        for (std::size_t i = 1; i < lines.size(); ++i) {    // bỏ dòng tiêu đề
            const auto columns = split(lines[i], '\t');
            if (columns.size() < 5 || columns[4].empty()) continue;     // SSID ẩn
            const std::string security = security_of(columns[3]);
            if (security.empty()) continue;                             // WEP/EAP: không hỗ trợ
            const std::string ssid = decode_ssid(columns[4]);
            const int signal = std::atoi(columns[2].c_str());
            auto it = strongest.find(ssid);
            if (it == strongest.end() || it->second["signal_dbm"].get<int>() < signal) {
                strongest[ssid] = {{"ssid", ssid}, {"signal_dbm", signal}, {"security", security},
                                   {"current", !current_ssid_.empty() && ssid == current_ssid_}};
            }
        }

        json networks = json::array();
        for (auto& [ssid, network] : strongest) networks.push_back(std::move(network));
        std::sort(networks.begin(), networks.end(), [](const json& lhs, const json& rhs) {
            return lhs["signal_dbm"].get<int>() > rhs["signal_dbm"].get<int>();
        });

        finish({{"networks", std::move(networks)}});
    });
}

/* Kết nối mạng mới, lưu cấu hình.
 * + ssid: tên mạng, dạng chuỗi byte thật (chưa escape)
 * + psk rỗng là mạng mở
 * + hidden: true khi người dùng tự gõ SSID. Khi đó wpa_supplicant
 *   sẽ gửi probe có SSID để tìm cả AP ẩn.
 * on_result: callback kết thúc.
 *
 * Các bước: find_network -> (add_network) -> configure -> select -> wait_connected -> save_connected.
 * Bước nào lỗi thì restore_others() đưa wpa_supplicant về như cũ.
 */
void Wifi::connect(const std::string& ssid, const std::string& psk, bool hidden, ResultHandler on_result) {
    if (ssid.empty() || ssid.size() > 32 || (!psk.empty() && !valid_psk(psk))) {
        return on_result(nullptr, WebError::invalid_value);
    }
    if (busy_) return on_result(nullptr, WebError::busy);
    if (!wpa_.up()) return on_result(nullptr, WebError::unavailable);
    busy_ = true;
    on_result_ = std::move(on_result);
    connect_ = ConnectJob{};
    connect_.ssid   = ssid;
    connect_.psk    = psk;
    connect_.hidden = hidden;
    SN_LOG_NOTICE("wpa", "connect requested ssid=%s", log::quote(ssid).c_str());
    find_network();
}

/* Nếu SSID đã có trong cấu hình thì dùng lại id đó để cập nhật mật khẩu, thay vì tạo bản trùng.
 *
 * Reply của LIST_NETWORKS:
 *   network id / ssid / bssid / flags
 *   0    HomeWifi    any	[CURRENT]
 *   1    Office      any	[DISABLED]
 */
void Wifi::find_network() {
    wpa_.request("LIST_NETWORKS", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);
        const auto lines = split(reply, '\n');
        for (std::size_t i = 1; i < lines.size(); ++i) {
            const auto columns = split(lines[i], '\t');
            if (columns.size() >= 2 && decode_ssid(columns[1]) == connect_.ssid) {
                connect_.id = std::atoi(columns[0].c_str());
            }
        }

        if (connect_.id >= 0) return configure();
        add_network();
    });
}

void Wifi::add_network() {
    wpa_.request("ADD_NETWORK", [this](bool replied, const std::string& new_id) {
        if (!replied || new_id.empty() || !std::isdigit(static_cast<unsigned char>(new_id.front()))) {
            return finish(nullptr, replied ? WebError::invalid_value : WebError::unavailable);
        }
        connect_.id    = std::atoi(new_id.c_str());
        connect_.added = true;
        configure();
    });
}

// Ghi SSID và mật khẩu vào network. Các lệnh SET_NETWORK được gửi liền nhau, chờ đủ reply mới đi tiếp.
void Wifi::configure() {
    const std::string set_network = "SET_NETWORK " + std::to_string(connect_.id) + " ";
    std::vector<std::string> commands = {
        set_network + "ssid " + hex(connect_.ssid),
        set_network + "scan_ssid " + (connect_.hidden ? "1" : "0")
    };

    if (connect_.psk.empty()) {
        commands.push_back(set_network + "key_mgmt NONE");
    }
    else {
        commands.push_back(set_network + "key_mgmt WPA-PSK");
        commands.push_back(set_network + "psk \"" + connect_.psk + "\"");
    }

    connect_.pending_sets = commands.size();
    connect_.set_failed   = false;
    for (const auto& command : commands) {
        wpa_.request(command, [this](bool replied, const std::string& reply) {
            if (!command_ok(replied, reply)) connect_.set_failed = true;
            if (--connect_.pending_sets > 0) return;
            if (connect_.set_failed) return restore_others(WebError::invalid_value);
            select();
        });
    }
}

void Wifi::select() {
    wpa_.request("SELECT_NETWORK " + std::to_string(connect_.id), [this](bool replied, const std::string& reply) {
        if (!command_ok(replied, reply)) {
            return restore_others(replied ? WebError::invalid_value : WebError::unavailable);
        }
        wait_connected();
    });
}

// Chờ kết nối xong, hoặc wpa_supplicant báo sai mật khẩu, hoặc hết kConnectWait.
void Wifi::wait_connected() {
    const auto is_result = [](const std::string& event) {
        return event.rfind("CTRL-EVENT-CONNECTED", 0) == 0 ||
               (event.rfind("CTRL-EVENT-SSID-TEMP-DISABLED", 0) == 0 &&
                event.find("reason=WRONG_KEY") != std::string::npos);
    };

    wait_event(is_result, kConnectWait, [this](const std::string& event) {
        if (event.rfind("CTRL-EVENT-CONNECTED", 0) == 0) return save_connected();
        restore_others(event.empty() ? WebError::timeout : WebError::auth_failed);
    });
}

void Wifi::save_connected() {
    SN_LOG_NOTICE("wpa", "connected id=%d", connect_.id);
    // SELECT_NETWORK tắt các network khác, bật lại để còn mạng dự phòng.
    wpa_.request("ENABLE_NETWORK all", [](bool, const std::string&) {});
    wpa_.request("SAVE_CONFIG", [this](bool replied, const std::string& reply) {
        if (!command_ok(replied, reply)) SN_LOG_WARN("wpa", "save config failed: %s", reply.c_str());
        finish();
    });
}

// Connect thất bại, khôi phục về trạng thái trước đó
void Wifi::restore_others(WebError error) {
    SN_LOG_WARN("wpa", "connect failed: %s id=%d", error_name(error), connect_.id);
    if (connect_.added) wpa_.request("REMOVE_NETWORK " + std::to_string(connect_.id), [](bool, const std::string&) {});
    wpa_.request("ENABLE_NETWORK all", [](bool, const std::string&) {});
    wpa_.request("REASSOCIATE", [this, error](bool, const std::string&) { finish(nullptr, error); });
}

// Quên mạng đang kết nối
void Wifi::forget(ResultHandler on_result) {
    if (busy_) return on_result(nullptr, WebError::busy);
    if (!wpa_.up()) return on_result(nullptr, WebError::unavailable);
    busy_ = true;
    on_result_ = std::move(on_result);
    wpa_.request("STATUS", [this](bool replied, const std::string& reply) {
        if (!replied) return finish(nullptr, WebError::unavailable);
        const auto fields = key_values(reply);
        if (!fields.count("id")) return finish();
        SN_LOG_NOTICE("wpa", "forget id=%s ssid=%s", fields.at("id").c_str(),
                      fields.count("ssid") ? log::quote(fields.at("ssid")).c_str() : "?");
        wpa_.request("REMOVE_NETWORK " + fields.at("id"), [this](bool remove_replied, const std::string& remove_reply) {
            if (!command_ok(remove_replied, remove_reply)) {
                return finish(nullptr, remove_replied ? WebError::invalid_value : WebError::unavailable);
            }
            wpa_.request("SAVE_CONFIG", [this](bool, const std::string&) { finish(); });
        });
    });
}

} // namespace sensornode::web
