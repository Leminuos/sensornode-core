#include "otad/install/installer.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/core/process.h"
#include "common/core/timer.h"

#include <progress_ipc.h>

#include <sys/epoll.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <regex>
#include <vector>

namespace sensornode::ota {

namespace {

using namespace std::chrono_literals;

constexpr auto kProgressRetryPeriod = 500ms;

std::string field(const char* chars, std::size_t max_len) {
    return std::string(chars, strnlen(chars, max_len));
}

const std::regex kHttpErrorPattern(R"(http[^0-9]*[45][0-9][0-9])");   // "HTTP error code 404"

const std::vector<const char*> kSignatureKeywords = {
    "signature", "signed", "verify", "certificate",
};

const std::vector<const char*> kChecksumKeywords = {
    "hash", "sha256", "checksum",
};

const std::vector<const char*> kIncompatibleKeywords = {
    "hardware", "compatib",
};

const std::vector<const char*> kInvalidImageKeywords = {
    "sw-description", "cpio", "corrupt", "invalid image", "parse", "magic",
};

const std::vector<const char*> kNetworkKeywords = {
    "resolve", "connect", "refused", "timed out", "timeout", "unreachable",
    "network", "recv failure", "failure when receiving", "channel", "curl",
};

const std::vector<const char*> kWriteKeywords = {
    "write", "no space", "partition", "device", "mmc", "i/o error",
};

bool contains_any(const std::string& text, const std::vector<const char*>& keywords) {
    return std::any_of(keywords.begin(), keywords.end(), [&](const char* keyword) {
        return text.find(keyword) != std::string::npos;
    });
}

class SwupdateInstaller final : public Installer {
public:
    SwupdateInstaller() : progress_retry_([this](std::uint64_t) { connect_progress(); }) {
        proc_.on_output([this](const std::string& line) { handle_output(line); });
        proc_.on_exit([this](const Process::ExitStatus& status) { handle_exit(status); });
    }

    ~SwupdateInstaller() override {
        close_progress();
    }

    bool start(const std::string& url) override {
        error_code_.clear();

        try {
            proc_.start({kSwupdateTool, url});
        } catch (const std::exception& e) {
            SN_LOG_ERR("swupdate", "cannot start %s: %s", kSwupdateTool, e.what());
            return false;
        }

        SN_LOG_INFO("swupdate", "spawned pid=%d tool=%s", static_cast<int>(proc_.pid()), kSwupdateTool);
        start_progress();
        return true;
    }

private:
    void handle_output(const std::string& line) {
        SN_LOG_INFO("swupdate", "%s", line.c_str());
        if (line.find("ERROR") == std::string::npos) return;

        std::string text = line;
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
            return std::tolower(c);
        });

        if (std::regex_search(text, kHttpErrorPattern))     error_code_ = "http_error";
        else if (contains_any(text, kSignatureKeywords))    error_code_ = "signature_error";
        else if (contains_any(text, kChecksumKeywords))     error_code_ = "checksum_error";
        else if (contains_any(text, kIncompatibleKeywords)) error_code_ = "incompatible";
        else if (contains_any(text, kInvalidImageKeywords)) error_code_ = "invalid_image";
        else if (contains_any(text, kNetworkKeywords))      error_code_ = "network_error";
        else if (contains_any(text, kWriteKeywords))        error_code_ = "write_error";
        else                                                error_code_ = "unknown";
    }

    void handle_exit(const Process::ExitStatus& status) {
        stop_progress();
        SN_LOG_INFO("swupdate", "finished: %s", status.describe().c_str());
        
        if (status.success()) {
            on_event_({EventType::install_ok});
        } else {
            on_event_({EventType::install_failed, 0, {}, error_code_.empty() ? "unknown" : error_code_});
        }
    }

    /**
     * SWUpdate báo tiến độ qua socket kProgressSocket. Socket chỉ có khi SWUpdate chạy,
     * nên kết nối lại mỗi kProgressRetryPeriod cho tới khi kết nối được.
     */
    void start_progress() {
        stop_progress();
        last_step_ = 0;
        connect_progress();
        if (progress_fd_ < 0) progress_retry_.start_periodic(kProgressRetryPeriod);
    }

    void stop_progress() {
        progress_retry_.stop();
        close_progress();
    }

    void connect_progress() {
        const int fd = progress_ipc_connect_with_path(kProgressSocket, false);
        if (fd < 0) return;

        progress_retry_.stop();
        progress_fd_ = fd;
        EventLoop::instance().add(progress_fd_, EPOLLIN, [this](std::uint32_t) {
            on_progress_readable();
        });
        SN_LOG_INFO("swupdate", "progress connected path=%s", kProgressSocket);
    }

    void on_progress_readable() {
        const int fd = progress_fd_;

        progress_msg msg{};
        const int n = progress_ipc_receive(&progress_fd_, &msg);
        if (n > 0) {
            handle_progress(msg);
            return;
        }
        if (n == 0) return;

        SN_LOG_DEBUG("swupdate", "progress disconnected ret=%d", n);
        EventLoop::instance().remove(fd);
        if (progress_fd_ >= 0) {
            ::close(progress_fd_);
            progress_fd_ = -1;
        }
    }

    void handle_progress(const progress_msg& msg) {
        switch (msg.status) {
        case DOWNLOAD:
            on_event_({
                EventType::download_progress,
                static_cast<int>(std::min(msg.dwl_percent,100u))
            });
            break;

        case RUN:
        case PROGRESS: {
            if (msg.nsteps == 0 || msg.cur_step == 0) return;

            const unsigned step = std::min(msg.cur_step, msg.nsteps);
            if (step != last_step_) {
                last_step_ = step;
                SN_LOG_INFO("swupdate", "step %u/%u image=%s handler=%s", step, msg.nsteps,
                            field(msg.cur_image, sizeof msg.cur_image).c_str(),
                            field(msg.hnd_name, sizeof msg.hnd_name).c_str());
            }

            const unsigned pct = ((step - 1) * 100 + std::min(msg.cur_percent, 100u)) / msg.nsteps;
            on_event_({
                EventType::install_progress,
                static_cast<int>(pct)
            });
            break;
        }

        default:
            SN_LOG_DEBUG("swupdate", "progress status=%u info=%s", static_cast<unsigned>(msg.status),
                         log::quote(field(msg.info, std::min<std::size_t>(msg.infolen, sizeof msg.info))).c_str());
            break;
        }
    }

    void close_progress() {
        if (progress_fd_ < 0) return;

        EventLoop::instance().remove(progress_fd_);
        ::close(progress_fd_);
        progress_fd_ = -1;
    }

    Process     proc_;
    std::string error_code_;

    Timer       progress_retry_;
    int         progress_fd_ = -1;
    unsigned    last_step_   = 0;
};

} // namespace

std::unique_ptr<Installer> make_swupdate_installer() {
    return std::make_unique<SwupdateInstaller>();
}

} // namespace sensornode::ota
