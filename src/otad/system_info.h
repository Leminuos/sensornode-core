#pragma once

#include <string>

namespace sensornode::ota {

struct SystemStatus {
    std::string sw_version;
    std::string running_slot;    // slot kernel đang mount làm rootfs
    std::string active_slot;     // slot U-Boot sẽ boot lần tới
    int         ustate     = -1;
    int         boot_count = -1;
    int         boot_limit = -1;

    bool reboot_pending() const {
        return !running_slot.empty() && !active_slot.empty() && (ustate == 1) && (running_slot != active_slot);
    }

    bool trial_boot() const {
        return !running_slot.empty() && !active_slot.empty() && (ustate == 1) && (running_slot == active_slot);
    }
};

class SystemInfo {
public:
    /**
     * Đọc trạng thái firmware và A/B
     */
    static SystemStatus read();

private:
    static void read_sw_version(SystemStatus& status);
    static void read_running_slot(SystemStatus& status);
    static void read_boot_env(SystemStatus& status);
};

} // namespace sensornode::ota
