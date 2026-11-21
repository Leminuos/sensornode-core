#pragma once

#include <sys/types.h>

#include <functional>
#include <string>
#include <vector>

namespace sensornode {

class EventLoop;

class Process {
public:
    struct ExitStatus {
        bool exited = false;    // false nghĩa là bị signal kill
        int  code   = 0;        // exit code khi exited
        bool success() const noexcept { return exited && code == 0; }
        std::string describe() const;
    };

    using OutputHandler = std::function<void(const std::string& line)>;
    using ExitHandler   = std::function<void(const ExitStatus&)>;

    explicit Process(EventLoop& loop);
    ~Process();

    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    void start(const std::vector<std::string>& argv);

    void kill(int signo);

    bool  running() const noexcept { return pid_ > 0; }
    pid_t pid() const noexcept { return pid_; }

    void on_output(OutputHandler handler) { on_output_ = std::move(handler); }
    void on_exit(ExitHandler handler)     { on_exit_ = std::move(handler); }

private:
    void on_pidfd_ready();
    void read_output();
    void emit_lines();
    void flush_partial();
    void close_output();
    void reap(ExitStatus& status);

    EventLoop&    loop_;
    pid_t         pid_    = -1;
    int           pidfd_  = -1; // một file descriptor đại diện cho một tiến trình.
    int           out_fd_ = -1;
    std::string   partial_;
    OutputHandler on_output_;
    ExitHandler   on_exit_;
};

} // namespace sensornode
