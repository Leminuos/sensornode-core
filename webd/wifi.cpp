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

constexpr auto kScanWait    = 10s;
constexpr auto kConnectWait = 25s;

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream in(s);
    while (std::getline(in, cur, sep)) out.push_back(cur);
    return out;
}

std::map<std::string, std::string> key_values(const std::string& text) {
    std::map<std::string, std::string> kv;
    for (const auto& line : split(text, '\n')) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return kv;
}

// wpa_supplicant in SSID bằng printf_encode: \\, \", \e, \n, \r, \t, \xHH.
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

std::string hex(const std::string& s) {
    std::string out;
    char buf[3];
    for (const unsigned char c : s) {
        std::snprintf(buf, sizeof buf, "%02x", c);
        out += buf;
    }
    return out;
}

// Cờ trong SCAN_RESULTS, vd "[WPA2-PSK-CCMP][ESS]". Trả về rỗng với mạng không hỗ trợ (WEP, EAP).
std::string security_of(const std::string& flags) {
    const bool sae = flags.find("SAE") != std::string::npos;
    const bool psk = flags.find("PSK") != std::string::npos;
    if (flags.find("EAP") != std::string::npos || flags.find("WEP") != std::string::npos) return {};
    if (sae && psk) return "WPA2/WPA3";
    if (sae) return "WPA3";
    if (psk) return "WPA2";
    return "open";
}

std::string security_of_key_mgmt(const std::string& km) {
    if (km == "SAE") return "WPA3";
    if (km == "WPA2-PSK" || km == "WPA2-PSK-SHA256") return "WPA2";
    if (km == "WPA-PSK") return "WPA";
    if (km == "NONE") return "Open";
    return km;
}

bool valid_psk(const std::string& psk) {
    return psk.size() >= 8 && psk.size() <= 63 &&
           std::all_of(psk.begin(), psk.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; });
}

bool is_ok(bool ok, const std::string& text) {
    return ok && text.rfind("OK", 0) == 0;
}

} // namespace

Wifi::Wifi(EventLoop& loop, std::string ctrl_path, std::string local_dir)
    : wpa_(loop, std::move(ctrl_path), std::move(local_dir)),
      wait_timer_(loop, [this](std::uint64_t) {
          auto cb = std::move(wait_cb_);
          stop_wait();
          if (cb) cb("");
      }) {
    wpa_.on_event([this](const std::string& ev) {
        SN_LOG_DEBUG("wpa", "event %s", ev.c_str());
        if (wait_match_ && wait_match_(ev)) {
            auto cb = std::move(wait_cb_);
            stop_wait();
            cb(ev);
        }
    });
}

void Wifi::wait_event(std::function<bool(const std::string&)> match, std::chrono::milliseconds timeout,
                      std::function<void(const std::string&)> cb) {
    wait_match_ = std::move(match);
    wait_cb_    = std::move(cb);
    wait_timer_.start_oneshot(timeout);
}

void Wifi::stop_wait() {
    wait_timer_.stop();
    wait_match_ = nullptr;
    wait_cb_    = nullptr;
}

void Wifi::finish(const std::string& error, const json& result) {
    busy_ = false;
    auto done = std::move(done_);
    done_ = nullptr;
    if (done) done(error, result);
}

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

void Wifi::scan(Done cb) {
    if (busy_) return cb("busy", nullptr);
    if (!wpa_.up()) return cb("unavailable", nullptr);
    busy_ = true;
    done_ = std::move(cb);
    wpa_.request("SCAN", [this](bool ok, const std::string& text) {
        if (!ok) return finish("unavailable", nullptr);
        // FAIL-BUSY: đang có lượt quét khác, chờ kết quả của lượt đó.
        if (text.rfind("OK", 0) != 0 && text.rfind("FAIL-BUSY", 0) != 0) {
            SN_LOG_WARN("wpa", "scan refused: %s", text.c_str());
            return read_scan_results();
        }
        wait_event([](const std::string& ev) { return ev.rfind("CTRL-EVENT-SCAN-RESULTS", 0) == 0; }, kScanWait,
                   [this](const std::string&) { read_scan_results(); });
    });
}

void Wifi::read_scan_results() {
    wpa_.request("SCAN_RESULTS", [this](bool ok, const std::string& text) {
        if (!ok) return finish("unavailable", nullptr);
        std::map<std::string, json> best;
        const auto lines = split(text, '\n');
        for (std::size_t i = 1; i < lines.size(); ++i) {     // dòng đầu là tiêu đề
            const auto f = split(lines[i], '\t');
            if (f.size() < 5 || f[4].empty()) continue;      // SSID ẩn
            const std::string sec = security_of(f[3]);
            if (sec.empty()) continue;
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
        finish("", {{"networks", std::move(nets)}});
    });
}

void Wifi::connect(const std::string& ssid, const std::string& psk, bool hidden, Done cb) {
    if (ssid.empty() || ssid.size() > 32 || (!psk.empty() && !valid_psk(psk))) return cb("invalid_value", nullptr);
    if (busy_) return cb("busy", nullptr);
    if (!wpa_.up()) return cb("unavailable", nullptr);
    busy_ = true;
    done_ = std::move(cb);
    SN_LOG_NOTICE("wpa", "connect requested ssid=%s", log::quote(ssid).c_str());

    // Dùng lại network trùng SSID trong cấu hình, không có thì thêm mới.
    wpa_.request("LIST_NETWORKS", [this, ssid, psk, hidden](bool ok, const std::string& text) {
        if (!ok) return finish("unavailable", nullptr);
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
                    if (*failed) return restore_others(id, added, "invalid_value");
                    select(id, added);
                });
            }
        };
        if (existing >= 0) return configure(existing, false);
        wpa_.request("ADD_NETWORK", [this, configure](bool ok2, const std::string& t) {
            if (!ok2 || t.empty() || !std::isdigit(static_cast<unsigned char>(t.front()))) {
                return finish(ok2 ? "invalid_value" : "unavailable", nullptr);
            }
            configure(std::atoi(t.c_str()), true);
        });
    });
}

void Wifi::select(int id, bool added) {
    wpa_.request("SELECT_NETWORK " + std::to_string(id), [this, id, added](bool ok, const std::string& t) {
        if (!is_ok(ok, t)) return restore_others(id, added, ok ? "invalid_value" : "unavailable");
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
                    finish("");
                });
                return;
            }
            restore_others(id, added, ev.empty() ? "timeout" : "auth_failed");
        });
    });
}

// Kết nối không được: bỏ network vừa thêm, bật lại các network cũ để thiết bị nối lại mạng trước.
void Wifi::restore_others(int id, bool added, const std::string& error) {
    SN_LOG_WARN("wpa", "connect failed: %s id=%d", error.c_str(), id);
    if (added) wpa_.request("REMOVE_NETWORK " + std::to_string(id), [](bool, const std::string&) {});
    wpa_.request("ENABLE_NETWORK all", [](bool, const std::string&) {});
    wpa_.request("REASSOCIATE", [this, error](bool, const std::string&) { finish(error, nullptr); });
}

void Wifi::forget(Done cb) {
    if (busy_) return cb("busy", nullptr);
    if (!wpa_.up()) return cb("unavailable", nullptr);
    busy_ = true;
    done_ = std::move(cb);
    wpa_.request("STATUS", [this](bool ok, const std::string& text) {
        if (!ok) return finish("unavailable", nullptr);
        const auto kv = key_values(text);
        if (!kv.count("id")) return finish("");
        SN_LOG_NOTICE("wpa", "forget id=%s ssid=%s", kv.at("id").c_str(),
                      kv.count("ssid") ? log::quote(kv.at("ssid")).c_str() : "?");
        wpa_.request("REMOVE_NETWORK " + kv.at("id"), [this](bool ok2, const std::string& t) {
            if (!is_ok(ok2, t)) return finish(ok2 ? "invalid_value" : "unavailable", nullptr);
            wpa_.request("SAVE_CONFIG", [this](bool, const std::string&) { finish(""); });
        });
    });
}

} // namespace sensornode::web
