#include "webd/wifi.h"

#include "common/log.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <sstream>
#include <vector>

namespace sensornode::web {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kScanWait    = 10s; // chờ CTRL-EVENT-SCAN-RESULTS tối đa 10 s
constexpr auto kConnectWait = 25s; // chờ kết nối tối đa 25 s

// Hàm tách chuỗi theo ký tự phân cách
std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream in(s);
    while (std::getline(in, cur, sep)) out.push_back(cur);
    return out;
}

/* Hàm parse reply mỗi dòng dạng key=value thành std::map
 * Ví dụ:
 *   wpa_state=COMPLETED -> kv["wpa_state"] = "COMPLETED"
 *   ssid=HomeWifi       -> kv["ssid"]      = "HomeWifi"
 *   id=0                -> kv["id"]        = "0"
 */
std::map<std::string, std::string> key_values(const std::string& text) {
    std::map<std::string, std::string> kv;
    for (const auto& line : split(text, '\n')) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return kv;
}

/* Hàm chuyển SSID từ dạng escape của wpa_supplicant về chuỗi byte thật
 * Ví dụ:
 * + "Nha\x20Pei"  -> "Nha Pei"
 * + "Caf\xc3\xa9" -> "Café"     (UTF-8)
 * + "a\\b"        -> "a\b"
 */
std::string decode_ssid(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) {
            out += s[i];
            continue;
        }
        const char c = s[++i];
        switch (c) {
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'e': out += '\033'; break;
        case 'x':
            if (i + 2 < s.size()) {
                out += static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
                i += 2;
            }
            break;
        default: out += c; break;
        }
    }
    return out;
}

// Hàm mã hoá SSID thành chuỗi hex. Ví dụ "Home" -> "486f6d65".
std::string hex(const std::string& s) {
    std::string out;
    char buf[3];
    for (const unsigned char c : s) {
        std::snprintf(buf, sizeof buf, "%02x", c);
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
std::string security_of_key_mgmt(const std::string& km) {
    if (km == "SAE") return "WPA3";
    if (km == "WPA2-PSK" || km == "WPA2-PSK-SHA256") return "WPA2";
    if (km == "WPA-PSK") return "WPA";
    if (km == "NONE") return "Open";
    return km;
}

// Hàm kiểm tra mật khẩu WPA theo chuẩn 802.11i
bool valid_psk(const std::string& psk) {
    return psk.size() >= 8 && psk.size() <= 63 &&
           std::all_of(psk.begin(), psk.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; });
}

// Hàm cho biết request có thành công không
bool is_ok(bool ok, const std::string& text) {
    return ok && text.rfind("OK", 0) == 0;
}

} // namespace

Wifi::Wifi(EventLoop& loop, std::string ctrl_path, std::string local_dir)
    : wpa_(loop, std::move(ctrl_path), std::move(local_dir)),
      wait_timer_(loop, [this](std::uint64_t) {
          auto cb = std::move(wait_cb_);
          stop_wait();
          if (cb) cb(""); // timeout: gọi callback với sự kiện rỗng
      }) {
    wpa_.on_event([this](const std::string& ev) {
        SN_LOG_DEBUG("wpa", "event %s", ev.c_str());
        if (wait_match_ && wait_match_(ev)) {
            auto cb = std::move(wait_cb_);
            stop_wait();
            cb(ev); // gọi callback với sự kiện
        }
    });
}

/* Bắt đầu chờ sự kiện
 * + match: hàm điều kiện nhận chuỗi sự kiện, trả true nếu đó là sự kiện cần.
 */
void Wifi::wait_event(std::function<bool(const std::string&)> match, std::chrono::milliseconds timeout,
                      std::function<void(const std::string&)> cb) {
    wait_match_ = std::move(match);
    wait_cb_    = std::move(cb);
    wait_timer_.start_oneshot(timeout);
}

// Huỷ chờ sự kiện
void Wifi::stop_wait() {
    wait_timer_.stop();
    wait_match_ = nullptr;
    wait_cb_    = nullptr;
}

// Kết thúc thao tác hiện tại
void Wifi::finish(const json& result, WebError error) {
    busy_ = false;
    auto done = std::move(done_);
    done_ = nullptr;
    if (done) done(result, error);
}

// Hàm lấy trạng thái WiFi hiện tại 
void Wifi::status(Status cb) {
    wpa_.request("STATUS", [this, cb](bool ok, const std::string& text) {
        if (!ok) return cb(nullptr);
        const auto kv = key_values(text);
        const auto state = kv.find("wpa_state");
        const bool connected = state != kv.end() && state->second == "COMPLETED";
        json st = {{"connected", connected}, {"ssid", nullptr}, {"signal_dbm", nullptr}, {"security", nullptr}};
        if (!connected) {
            current_ssid_.clear();
            return cb(st);
        }
        current_ssid_ = kv.count("ssid") ? decode_ssid(kv.at("ssid")) : std::string();
        st["ssid"]     = current_ssid_;
        st["security"] = kv.count("key_mgmt") ? json(security_of_key_mgmt(kv.at("key_mgmt"))) : json(nullptr);
        wpa_.request("SIGNAL_POLL", [cb, st](bool ok2, const std::string& text2) mutable {
            const auto kv2 = key_values(text2);
            if (ok2 && kv2.count("RSSI")) st["signal_dbm"] = std::atoi(kv2.at("RSSI").c_str());
            cb(st);
        });
    });
}

// Quét các mạng WiFi xung quanh và trả về danh sách mạng
void Wifi::scan(Done cb) {
    if (busy_) return cb(nullptr, WebError::busy);
    if (!wpa_.up()) return cb(nullptr, WebError::unavailable);
    busy_ = true;
    done_ = std::move(cb);
    wpa_.request("SCAN", [this](bool ok, const std::string& text) {
        if (!ok) return finish(nullptr, WebError::unavailable);
        // FAIL-BUSY: đang có lượt quét khác, chờ kết quả của lượt đó.
        if (text.rfind("OK", 0) != 0 && text.rfind("FAIL-BUSY", 0) != 0) {
            SN_LOG_WARN("wpa", "scan refused: %s", text.c_str());
            return read_scan_results();
        }
        wait_event([](const std::string& ev) { return ev.rfind("CTRL-EVENT-SCAN-RESULTS", 0) == 0; }, kScanWait,
                   [this](const std::string&) { read_scan_results(); });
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
    wpa_.request("SCAN_RESULTS", [this](bool ok, const std::string& text) {
        if (!ok) return finish(nullptr, WebError::unavailable);
        std::map<std::string, json> best;
        const auto lines = split(text, '\n');
        for (std::size_t i = 1; i < lines.size(); ++i) {    // bỏ dòng tiêu đề
            const auto f = split(lines[i], '\t');
            if (f.size() < 5 || f[4].empty()) continue;     // SSID ẩn
            const std::string sec = security_of(f[3]);
            if (sec.empty()) continue;                      // WEP/EAP: không hỗ trợ
            const std::string ssid = decode_ssid(f[4]);
            const int signal = std::atoi(f[2].c_str());
            auto it = best.find(ssid);
            if (it == best.end() || it->second["signal_dbm"].get<int>() < signal) {
                best[ssid] = {{"ssid", ssid}, {"signal_dbm", signal}, {"security", sec},
                              {"current", !current_ssid_.empty() && ssid == current_ssid_}};
            }
        }
        json nets = json::array();
        for (auto& [ssid, n] : best) nets.push_back(std::move(n));
        std::sort(nets.begin(), nets.end(), [](const json& a, const json& b) {
            return a["signal_dbm"].get<int>() > b["signal_dbm"].get<int>();
        });
        finish({{"networks", std::move(nets)}});
    });
}

/* Kết nối mạng mới, lưu cấu hình. 
 * + ssid: tên mạng, dạng chuỗi byte thật (chưa escape)
 * + psk rỗng là mạng mở
 * + hidden: true khi người dùng tự gõ SSID. Khi đó wpa_supplicant
 *   sẽ gửi probe có SSID để tìm cả AP ẩn.
 * cb: callback kết thúc.
 */ 
void Wifi::connect(const std::string& ssid, const std::string& psk, bool hidden, Done cb) {
    if (ssid.empty() || ssid.size() > 32 || (!psk.empty() && !valid_psk(psk))) {
        return cb(nullptr, WebError::invalid_value);
    }
    if (busy_) return cb(nullptr, WebError::busy);
    if (!wpa_.up()) return cb(nullptr, WebError::unavailable);
    busy_ = true;
    done_ = std::move(cb);
    SN_LOG_NOTICE("wpa", "connect requested ssid=%s", log::quote(ssid).c_str());

    /* Reply của LIST_NETWORKS:
     *   network id / ssid / bssid / flags
     *   0    HomeWifi    any	[CURRENT]
     *   1    Office      any	[DISABLED]
     */
    wpa_.request("LIST_NETWORKS", [this, ssid, psk, hidden](bool ok, const std::string& text) {
        if (!ok) return finish(nullptr, WebError::unavailable);
        int existing = -1;
        const auto lines = split(text, '\n');
        for (std::size_t i = 1; i < lines.size(); ++i) {
            const auto f = split(lines[i], '\t');
            if (f.size() >= 2 && decode_ssid(f[1]) == ssid) existing = std::atoi(f[0].c_str());
        }
        const auto configure = [this, ssid, psk, hidden](int id, bool added) {
            const std::string net = "SET_NETWORK " + std::to_string(id) + " ";
            std::vector<std::string> cmds = {net + "ssid " + hex(ssid), net + "scan_ssid " + (hidden ? "1" : "0")};
            if (psk.empty()) {
                cmds.push_back(net + "key_mgmt NONE");
            } else {
                cmds.push_back(net + "key_mgmt WPA-PSK");
                cmds.push_back(net + "psk \"" + psk + "\"");
            }
            auto remaining = std::make_shared<std::size_t>(cmds.size());
            auto failed    = std::make_shared<bool>(false);
            for (const auto& c : cmds) {
                wpa_.request(c, [this, id, added, remaining, failed](bool ok2, const std::string& t) {
                    if (!is_ok(ok2, t)) *failed = true;
                    if (--*remaining > 0) return;
                    if (*failed) return restore_others(id, added, WebError::invalid_value);
                    select(id, added);
                });
            }
        };

        // Nếu SSID đã có trong cấu hình thì dùng lại id đó để cập nhật mật khẩu, thay vì tạo bản trùng.
        if (existing >= 0) return configure(existing, false);
        wpa_.request("ADD_NETWORK", [this, configure](bool ok2, const std::string& t) {
            if (!ok2 || t.empty() || !std::isdigit(static_cast<unsigned char>(t.front()))) {
                return finish(nullptr, ok2 ? WebError::invalid_value : WebError::unavailable);
            }
            configure(std::atoi(t.c_str()), true);
        });
    });
}

// Chọn mạng và chờ kết nối
void Wifi::select(int id, bool added) {
    wpa_.request("SELECT_NETWORK " + std::to_string(id), [this, id, added](bool ok, const std::string& t) {
        if (!is_ok(ok, t)) return restore_others(id, added, ok ? WebError::invalid_value : WebError::unavailable);
        wait_event([](const std::string& ev) {
                       return ev.rfind("CTRL-EVENT-CONNECTED", 0) == 0 ||
                              (ev.rfind("CTRL-EVENT-SSID-TEMP-DISABLED", 0) == 0 &&
                               ev.find("reason=WRONG_KEY") != std::string::npos);
                   },
                   kConnectWait, [this, id, added](const std::string& ev) {
            if (ev.rfind("CTRL-EVENT-CONNECTED", 0) == 0) {
                SN_LOG_NOTICE("wpa", "connected id=%d", id);
                // SELECT_NETWORK tắt các network khác, bật lại để còn mạng dự phòng.
                wpa_.request("ENABLE_NETWORK all", [](bool, const std::string&) {});
                wpa_.request("SAVE_CONFIG", [this](bool ok2, const std::string& t2) {
                    if (!is_ok(ok2, t2)) SN_LOG_WARN("wpa", "save config failed: %s", t2.c_str());
                    finish();
                });
                return;
            }
            restore_others(id, added, ev.empty() ? WebError::timeout : WebError::auth_failed);
        });
    });
}

// Connect thất bại, khôi phục về trạng thái trước đó
void Wifi::restore_others(int id, bool added, WebError error) {
    SN_LOG_WARN("wpa", "connect failed: %s id=%d", error_name(error), id);
    if (added) wpa_.request("REMOVE_NETWORK " + std::to_string(id), [](bool, const std::string&) {});
    wpa_.request("ENABLE_NETWORK all", [](bool, const std::string&) {});
    wpa_.request("REASSOCIATE", [this, error](bool, const std::string&) { finish(nullptr, error); });
}

// Quên mạng đang kết nối
void Wifi::forget(Done cb) {
    if (busy_) return cb(nullptr, WebError::busy);
    if (!wpa_.up()) return cb(nullptr, WebError::unavailable);
    busy_ = true;
    done_ = std::move(cb);
    wpa_.request("STATUS", [this](bool ok, const std::string& text) {
        if (!ok) return finish(nullptr, WebError::unavailable);
        const auto kv = key_values(text);
        if (!kv.count("id")) return finish();
        SN_LOG_NOTICE("wpa", "forget id=%s ssid=%s", kv.at("id").c_str(),
                      kv.count("ssid") ? log::quote(kv.at("ssid")).c_str() : "?");
        wpa_.request("REMOVE_NETWORK " + kv.at("id"), [this](bool ok2, const std::string& t) {
            if (!is_ok(ok2, t)) return finish(nullptr, ok2 ? WebError::invalid_value : WebError::unavailable);
            wpa_.request("SAVE_CONFIG", [this](bool, const std::string&) { finish(); });
        });
    });
}

} // namespace sensornode::web
