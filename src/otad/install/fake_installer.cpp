#include "otad/install/installer.h"

#include "common/core/timer.h"

#include <chrono>
#include <cstdint>

namespace sensornode::ota {

namespace {

using namespace std::chrono_literals;

constexpr auto kStepPeriod  = 200ms;
constexpr int  kStepPercent = 10;
constexpr int  kFailAt      = 50;

class FakeInstaller final : public Installer {
public:
    FakeInstaller() : timer_([this](std::uint64_t) { step(); }) {}

    /**
     * url chứa "fail-download" thì lỗi lúc tải, chứa "fail" thì lỗi lúc ghi slot.
     * Đường dẫn file bắt đầu bằng '/' thì bỏ qua giai đoạn tải như SWUpdate thật.
     */
    bool start(const std::string& url) override {
        error_.clear();
        fail_download_ = url.find("fail-download") != std::string::npos;
        fail_install_  = !fail_download_ && url.find("fail") != std::string::npos;
        progress_ = !url.empty() && url.front() == '/' ? EventType::install_progress : EventType::download_progress;
        percent_  = 0;
        timer_.start_periodic(kStepPeriod);
        return true;
    }

private:
    void step() {
        percent_ += kStepPercent;

        if (progress_ == EventType::download_progress && fail_download_ && percent_ >= kFailAt) {
            finish({EventType::install_failed, 0, {}, "network_error"});
            return;
        }
        if (progress_ == EventType::install_progress && fail_install_ && percent_ >= kFailAt) {
            finish({EventType::install_failed, 0, {}, "checksum_error"});
            return;
        }

        if (percent_ > 100) {
            if (progress_ == EventType::install_progress) {
                finish({EventType::install_ok});
                return;
            }
            progress_ = EventType::install_progress;
            percent_  = 0;
        }
        on_event_({progress_, percent_});
    }

    void finish(const Event& event) {
        timer_.stop();
        on_event_(event);
    }

    Timer     timer_;
    EventType progress_ = EventType::download_progress;
    int       percent_  = 0;
    bool      fail_download_ = false;
    bool      fail_install_  = false;
};

} // namespace

std::unique_ptr<Installer> make_fake_installer() {
    return std::make_unique<FakeInstaller>();
}

} // namespace sensornode::ota
