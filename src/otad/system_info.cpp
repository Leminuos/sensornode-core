#include "otad/system_info.h"

#include "common/core/log.h"

#include <libuboot.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>

namespace sensornode::ota {

namespace {

constexpr const char* kSwVersions  = "/etc/sw-versions";
constexpr const char* kCmdline     = "/proc/cmdline";
constexpr const char* kFwEnvConfig = "/etc/fw_env.config";

constexpr const char* kSlotADev = "/dev/mmcblk0p1";
constexpr const char* kSlotBDev = "/dev/mmcblk0p2";

struct UbootCtxDeleter {
    void operator()(uboot_ctx* ctx) const { libuboot_exit(ctx); }
};
using UbootCtx = std::unique_ptr<uboot_ctx, UbootCtxDeleter>;

// libuboot_get_env trả về chuỗi malloc, caller phải free. Biến không tồn tại thì trả về chuỗi rỗng.
std::string get_env(uboot_ctx* ctx, const char* name) {
    std::unique_ptr<char, decltype(&std::free)> v(libuboot_get_env(ctx, name), &std::free);
    return v ? std::string(v.get()) : std::string();
}

int get_env_int(uboot_ctx* ctx, const char* name) {
    const std::string value = get_env(ctx, name);
    if (value.empty()) return -1;

    errno = 0;
    char* end = nullptr;
    const long number = std::strtol(value.c_str(), &end, 10);
    if (errno != 0 || *end != '\0' || number < 0 || number > 1'000'000) {
        SN_LOG_WARN("sys", "read failed source=bootenv: invalid %s='%s'", name, value.c_str());
        return -1;
    }
    return static_cast<int>(number);
}

} // namespace

void SystemInfo::read_sw_version(SystemStatus& status) {
    std::ifstream f(kSwVersions);
    if (!f) {
        SN_LOG_WARN("sys", "read failed source=sw-versions: %s", std::strerror(errno));
        return;
    }

    std::string line;
    std::getline(f, line);
    const auto first = line.find_first_not_of(" \t\r");
    const auto last  = line.find_last_not_of(" \t\r");
    if (first == std::string::npos) {
        SN_LOG_WARN("sys", "read failed source=sw-versions: empty file");
        return;
    }
    status.sw_version = line.substr(first, last - first + 1);
}

void SystemInfo::read_running_slot(SystemStatus& status) {
    std::ifstream f(kCmdline);
    if (!f) {
        SN_LOG_WARN("sys", "read failed source=cmdline: %s", std::strerror(errno));
        return;
    }

    std::stringstream ss;
    ss << f.rdbuf();

    std::string tok;
    while (ss >> tok) {
        if (tok.rfind("root=", 0) != 0) continue;
        const std::string dev = tok.substr(5);
        if (dev == kSlotADev) {
            status.running_slot = "A";
        } else if (dev == kSlotBDev) {
            status.running_slot = "B";
        } else {
            SN_LOG_WARN("sys", "read failed source=cmdline: root=%s is not an A/B slot", dev.c_str());
        }
        return;
    }
    SN_LOG_WARN("sys", "read failed source=cmdline: no root= parameter");
}

void SystemInfo::read_boot_env(SystemStatus& status) {
    uboot_ctx* raw = nullptr;
    if (libuboot_initialize(&raw, nullptr) < 0) {
        SN_LOG_WARN("sys", "read failed source=bootenv: libuboot_initialize failed");
        return;
    }
    UbootCtx ctx(raw);

    int ret = libuboot_read_config(ctx.get(), kFwEnvConfig);
    if (ret < 0) {
        SN_LOG_WARN("sys", "read failed source=bootenv: read config %s: %s", kFwEnvConfig, std::strerror(-ret));
        return;
    }

    ret = libuboot_open(ctx.get());
    if (ret < 0) {
        SN_LOG_WARN("sys", "read failed source=bootenv: open: %s", std::strerror(-ret));
        return;
    }

    status.active_slot = get_env(ctx.get(), "active_slot");
    status.ustate      = get_env_int(ctx.get(), "ustate");
    status.boot_count  = get_env_int(ctx.get(), "boot_count");
    status.boot_limit  = get_env_int(ctx.get(), "boot_limit");

    if (!status.active_slot.empty() && status.active_slot != "A" && status.active_slot != "B") {
        SN_LOG_WARN("sys", "read failed source=bootenv: invalid active_slot='%s'", status.active_slot.c_str());
        status.active_slot.clear();
    }

    libuboot_close(ctx.get());
}

SystemStatus SystemInfo::read() {
    SystemStatus st;
    read_sw_version(st);
    read_running_slot(st);
    read_boot_env(st);
    return st;
}

} // namespace sensornode::ota
