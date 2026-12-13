#pragma once

#include "otad/ota_types.h"

#include <memory>
#include <string>

namespace sensornode::ota {

constexpr const char* kSwupdateTool   = "/usr/bin/09-swupdate-args";
constexpr const char* kProgressSocket = "/tmp/swupdateprog";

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

std::unique_ptr<Installer> make_fake_installer();

std::unique_ptr<Installer> make_swupdate_installer();

} // namespace sensornode::ota
