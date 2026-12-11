#include "otad/install/swupdate_progress.h"

#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <progress_ipc.h>

#include <sys/epoll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace sensornode::ota {

namespace {

using namespace std::chrono_literals;

constexpr auto kRetryPeriod = 500ms;

std::string field(const char* chars, std::size_t max_len) {
    return std::string(chars, strnlen(chars, max_len));
}

} // namespace

ProgressClient::ProgressClient(std::string path, const EventHandler& handler)
    : path_(std::move(path)),
      handler_(handler),
      retry_([this](std::uint64_t) { try_connect(); }) {}

ProgressClient::~ProgressClient() {
    disconnect();
}

void ProgressClient::start() {
    stop();
    last_step_ = 0;
    try_connect();
    if (fd_ < 0) retry_.start_periodic(kRetryPeriod);
}

void ProgressClient::stop() {
    retry_.stop();
    disconnect();
}

void ProgressClient::try_connect() {
    const int fd = progress_ipc_connect_with_path(path_.c_str(), false);
    if (fd < 0) return;

    retry_.stop();
    fd_ = fd;
    EventLoop::instance().add(fd_, EPOLLIN, [this](std::uint32_t) { on_readable(); });
    SN_LOG_INFO("swupdate", "progress connected path=%s", path_.c_str());
}

void ProgressClient::on_readable() {
    const int fd = fd_;

    progress_msg msg{};
    const int n = progress_ipc_receive(&fd_, &msg);
    if (n > 0) {
        dispatch(msg);
        return;
    }
    if (n == 0) return;

    SN_LOG_DEBUG("swupdate", "progress disconnected ret=%d", n);
    EventLoop::instance().remove(fd);
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void ProgressClient::dispatch(const progress_msg& msg) {
    switch (msg.status) {
    case DOWNLOAD:
        handler_({EventType::download_progress, static_cast<int>(std::min(msg.dwl_percent, 100u))});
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
        handler_({EventType::install_progress, static_cast<int>(pct)});
        break;
    }

    default:
        SN_LOG_DEBUG("swupdate", "progress status=%u info=%s", static_cast<unsigned>(msg.status),
                     log::quote(field(msg.info, std::min<std::size_t>(msg.infolen, sizeof msg.info))).c_str());
        break;
    }
}

void ProgressClient::disconnect() {
    if (fd_ < 0) return;
    EventLoop::instance().remove(fd_);
    ::close(fd_);
    fd_ = -1;
}

} // namespace sensornode::ota
