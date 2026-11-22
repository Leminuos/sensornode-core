#pragma once

#include "common/core/process.h"
#include "otad/ota_types.h"

#include <string>
#include <vector>

namespace sensornode {
class EventLoop;
}

namespace sensornode::ota {

class Rebooter {
public:
    Rebooter(EventLoop& loop, std::vector<std::string> argv);

    Rebooter(const Rebooter&) = delete;
    Rebooter& operator=(const Rebooter&) = delete;

    bool start();

    // Lý do start() vừa thất bại. Lệnh reboot lỗi sau đó đi qua event reboot_failed.
    const std::string& error() const noexcept { return error_; }

    void on_event(EventHandler handler) { on_event_ = std::move(handler); }

private:
    Process                  proc_;
    std::vector<std::string> argv_;
    std::string              last_line_;
    std::string              error_;
    EventHandler             on_event_;
};

} // namespace sensornode::ota
