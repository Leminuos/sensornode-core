#include "webd/sysinfo.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/timex.h>
#include <sys/utsname.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>

namespace sensornode::web {

using nlohmann::json;

std::string SystemInfo::read_line(const std::string& path) {
    std::ifstream in(path);
    std::string s;
    std::getline(in, s);
    while (!s.empty() && (std::isspace(static_cast<unsigned char>(s.back())) || s.back() == '\0')) s.pop_back();
    return s;
}

bool SystemInfo::exists(const std::string& path) {
    struct stat sb{};
    return ::stat(path.c_str(), &sb) == 0;
}

std::string SystemInfo::os_release_value(const std::string& path, const std::string& key) {
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (line.rfind(key + "=", 0) != 0) continue;
        std::string v = line.substr(key.size() + 1);
        if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'')) v = v.substr(1, v.size() - 2);
        return v;
    }
    return {};
}

std::vector<std::string> SystemInfo::ipv4_addrs(const std::string& iface) {
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || iface != a->ifa_name) continue;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr, ip, sizeof ip);
        int prefix = 0;
        if (a->ifa_netmask) {
            prefix = __builtin_popcount(reinterpret_cast<sockaddr_in*>(a->ifa_netmask)->sin_addr.s_addr);
        }
        out.push_back(std::string(ip) + "/" + std::to_string(prefix));
    }
    freeifaddrs(list);
    return out;
}

// Default route của interface trong /proc/net/route, địa chỉ viết hex little-endian.
json SystemInfo::default_gateway(const std::string& iface) {
    std::ifstream in("/proc/net/route");
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
        std::istringstream f(line);
        std::string name, dest, gw;
        f >> name >> dest >> gw;
        if (name != iface || dest != "00000000") continue;
        in_addr a{};
        a.s_addr = static_cast<in_addr_t>(std::strtoul(gw.c_str(), nullptr, 16));
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &a, ip, sizeof ip);
        return ip;
    }
    return nullptr;
}

bool SystemInfo::link_up(const std::string& iface) {
    const std::string state = read_line("/sys/class/net/" + iface + "/operstate");
    return state == "up" || (state == "unknown" && read_line("/sys/class/net/" + iface + "/carrier") == "1");
}

std::string SystemInfo::ntp_server() {
    // Thứ tự đọc giống timesyncd: file chính rồi các drop-in, file sau ghi đè file trước.
    std::vector<std::string> files = {"/etc/systemd/timesyncd.conf"};
    std::vector<const char*> dirs = {
        "/lib/systemd/timesyncd.conf.d",
        "/usr/lib/systemd/timesyncd.conf.d",
        "/etc/systemd/timesyncd.conf.d"
    };

    for (const char* dir : dirs) {
        if (DIR* d = ::opendir(dir)) {
            std::vector<std::string> names;

            while (const dirent* e = ::readdir(d)) {
                const std::string n = e->d_name;
                if (n.size() > 5 && n.compare(n.size() - 5, 5, ".conf") == 0) {
                    names.push_back(std::string(dir) + "/" + n);
                }
            }

            ::closedir(d);
            std::sort(names.begin(), names.end());
            files.insert(files.end(), names.begin(), names.end());
        }
    }

    std::string server;
    for (const auto& f : files) {
        std::ifstream in(f);
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("NTP=", 0) != 0) continue;
            std::istringstream words(line.substr(4));
            std::string first;
            if (words >> first) server = first;
        }
    }

    return server;
}

std::int64_t SystemInfo::mtime_ms(const std::string& path) {
    struct stat sb{};
    if (::stat(path.c_str(), &sb) != 0) return 0;
    return static_cast<std::int64_t>(sb.st_mtim.tv_sec) * 1000 + sb.st_mtim.tv_nsec / 1000000;
}

std::string SystemInfo::read_image_type() {
    return os_release_value("/etc/os-release", "ID") == "sensornode" ? "product" : "dev";
}

json SystemInfo::read_device() {
    json dev = {
        {"hardware", nullptr},
        {"has_display", false},
        {"display", nullptr},
        {"kernel", nullptr},
        {"build", read_image_type()}
    };

    const std::string model = read_line("/proc/device-tree/model");
    if (!model.empty()) dev["hardware"] = model;

    utsname u{};
    if (::uname(&u) == 0) dev["kernel"] = u.release;

    std::string fb = read_line(kFbDir + "/name");
    if (!fb.empty()) {
        dev["has_display"] = true;
        if (fb.rfind("fb_", 0) == 0) fb = fb.substr(3);
        if (fb.size() > 5 && fb.compare(fb.size() - 5, 5, "drmfb") == 0) fb.resize(fb.size() - 5);
        std::transform(fb.begin(), fb.end(), fb.begin(), [](unsigned char c) { return std::toupper(c); });
        std::string size = read_line(kFbDir + "/virtual_size");
        std::replace(size.begin(), size.end(), ',', 'x');
        if (!size.empty()) {
            const auto x = size.find('x');
            fb += " " + size.substr(0, x) + "×" + size.substr(x + 1);
        }

        dev["display"] = fb;
    }

    return dev;
}

std::int64_t SystemInfo::boot_time_ms() {
    struct sysinfo si{};
    if (::sysinfo(&si) != 0) return 0;
    return wall_ms() - static_cast<std::int64_t>(si.uptime) * 1000;
}

json SystemInfo::read_resources() {
    json res = {
        {"ram", nullptr},
        {"data", nullptr}
    };

    std::ifstream in("/proc/meminfo");
    long long total = -1, avail = -1;
    for (std::string key; in >> key;) {
        long long kb = 0;
        in >> kb;
        if (key == "MemTotal:") total = kb;
        if (key == "MemAvailable:") avail = kb;
        in.ignore(64, '\n');
    }

    if (total > 0 && avail >= 0) {
        res["ram"] = {
            {"used", (total - avail) * 1024},
            {"total", total * 1024}
        };
    }

    struct statvfs vs{};
    if (::statvfs("/data", &vs) == 0) {
        const auto bs = static_cast<long long>(vs.f_frsize);
        res["data"] = {
            {"used", (static_cast<long long>(vs.f_blocks) - static_cast<long long>(vs.f_bfree)) * bs},
            {"total", static_cast<long long>(vs.f_blocks) * bs}
        };
    }

    return res;
}

json SystemInfo::read_network() {
    json ethernet = {
        {"up", false},
        {"addrs", json::array()},
        {"gateway", nullptr},
        {"speed_mbps", nullptr},
        {"duplex", nullptr},
        {"mac", nullptr}
    };

    const std::string mac = read_line("/sys/class/net/" + kEthIface + "/address");
    if (!mac.empty()) ethernet["mac"] = mac;
    if (link_up(kEthIface)) {
        ethernet["up"]      = true;
        ethernet["addrs"]   = ipv4_addrs(kEthIface);
        ethernet["gateway"] = default_gateway(kEthIface);
        const std::string speed = read_line("/sys/class/net/" + kEthIface + "/speed");
        if (!speed.empty() && speed.front() != '-') ethernet["speed_mbps"] = std::atoi(speed.c_str());
        const std::string duplex = read_line("/sys/class/net/" + kEthIface + "/duplex");
        if (duplex == "full" || duplex == "half") ethernet["duplex"] = duplex;
    }

    json wifi = nullptr;
    if (exists("/sys/class/net/" + kWifiIface)) {
        const bool up = link_up(kWifiIface);
        wifi = {
            {"connected", up},
            {"ssid", nullptr},
            {"signal_dbm", nullptr},
            {"addrs", up ? json(ipv4_addrs(kWifiIface)) : json::array()},
            {"security", nullptr}
        };
    }

    return {
        {"ethernet", std::move(ethernet)},
        {"wifi", std::move(wifi)}
    };
}

json SystemInfo::read_time() {
    // Unit có ProtectClock nên adjtimex có thể bị chặn, khi đó dựa vào file timesyncd tạo lúc đã đồng bộ.
    timex tx{};
    const bool synced = (::adjtimex(&tx) >= 0 && !(tx.status & STA_UNSYNC)) || exists("/run/systemd/timesync/synchronized");
    std::int64_t last = mtime_ms("/run/systemd/timesync/synchronized");
    if (last == 0) last = mtime_ms("/var/lib/systemd/timesync/clock");
    const std::string server = ntp_server();
    return {
        {"synced", synced},
        {"ntp_server", server.empty() ? json(nullptr) : json(server)},
        {"last_sync_ts", synced && last > 0 ? json(last) : json(nullptr)}
    };
}

} // namespace sensornode::web
