#pragma once

#include "otad/ota_types.h"

#include <memory>
#include <string>

namespace sensornode::ota {

class Installer {
public:
    virtual ~Installer() = default;

    virtual bool start(const std::string& url) = 0;

    const std::string& error() const noexcept { return error_; }

    void on_event(EventHandler handler) { on_event_ = std::move(handler); }

protected:
    EventHandler on_event_;
    std::string  error_;
};

// Giả lập tải + cài bằng timer, url chứa fail thì lỗi giữa lúc cài.
std::unique_ptr<Installer> make_fake_installer();

// Chạy `tool <url>` (09-swupdate-args)
std::unique_ptr<Installer> make_swupdate_installer(std::string tool, std::string progress_socket);

} // namespace sensornode::ota
