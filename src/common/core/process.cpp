#include "common/core/process.h"
#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <stdexcept>
#include <system_error>

/* Biến toàn cục của hệ thống, chứa các biến môi trường (PATH, HOME...) của tiến trình hiện tại.
 * Nó sẽ được truyền cho tiến trình con.
 */
extern char** environ;

namespace sensornode {

namespace {

constexpr auto kPidfd = static_cast<idtype_t>(3);

constexpr std::size_t kReadChunk = 4096;  // Mỗi lần đọc tối đa 4096 byte từ pipe
constexpr std::size_t kMaxLine   = 1024;  // Mỗi dòng output dài tối đa 1024 ký tự

// Hàm này gọi thẳng lệnh hệ thống pidfd_open qua syscall().
int pidfd_open(pid_t pid) {
    return static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
}

// [[noreturn]] báo cho trình biên dịch biết hàm này không bao giờ trả về.
[[noreturn]] void throw_errno(int err, const std::string& what) {
    throw std::system_error(err, std::generic_category(), what);
}

struct UniqueFd {
    int fd = -1;
    ~UniqueFd() { if (fd >= 0) ::close(fd); }
    int release() { const int f = fd; fd = -1; return f; }
};

// File actions: các thao tác trên file descriptor như nối stdin vào /dev/null và nối stdout, stderr vào pipe.
struct SpawnAttr {
    posix_spawnattr_t a;
    SpawnAttr()  { posix_spawnattr_init(&a); }
    ~SpawnAttr() { posix_spawnattr_destroy(&a); }
};

// Attributes: các thuộc tính của tiến trình như signal mask, signal mặc định và process group.
struct SpawnActions {
    posix_spawn_file_actions_t a;
    SpawnActions()  { posix_spawn_file_actions_init(&a); }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&a); }
};

} // namespace

// Hàm tạo chuỗi mô tả cách tiến trình kết thúc
std::string Process::ExitStatus::describe() const {
    if (exited) return "exit code " + std::to_string(code);
    const char* name = sigabbrev_np(code);
    return name ? std::string("killed by SIG") + name : "killed by signal " + std::to_string(code);
}

Process::~Process() {
    close_output();
    if (!running()) return;

    SN_LOG_WARN("proc", "killing child pid=%d", static_cast<int>(pid_));
    ::kill(-pid_, SIGKILL);
    ExitStatus st;
    reap(st);
    EventLoop::instance().remove(pidfd_);
    ::close(pidfd_);
}

void Process::start(const std::vector<std::string>& argv) {
    if (running()) throw std::logic_error("Process::start: already running");
    if (argv.empty()) throw std::invalid_argument("Process::start: empty argv");

    // Tạo pipe
    int p[2];

    /* pipe2 tạo pipe: p[0] là đầu đọc, p[1] là đầu ghi.
     * Cờ O_CLOEXEC đánh dấu cả hai fd của pipe tự đóng khi tiến trình con chuyển sang chạy chương trình mới,
     */
    if (pipe2(p, O_CLOEXEC) < 0) throw_errno(errno, "pipe2");

    // Hai fd được bọc vào UniqueFd, nên nếu bước nào sau đó ném exception thì chúng tự đóng.
    UniqueFd rd{p[0]};
    UniqueFd wr{p[1]};

    // O_NONBLOCK khiến lệnh đọc trả về ngay khi hết dữ liệu thay vì đứng chờ.
    if (fcntl(rd.fd, F_SETFL, O_NONBLOCK) < 0) throw_errno(errno, "fcntl(O_NONBLOCK)");

    /* Danh sách việc cần thực hiện bên trong tiến trình con trước khi chương trình mới chạy:
     * + stdin nối vào /dev/null, nên con đọc bàn phím sẽ thấy rỗng ngay và không bị treo chờ nhập.
     * + stdout và stderr đều nối vào đầu ghi của pipe. Mọi thứ con in ra, kể cả lỗi, đều chảy về cha.
     */

    SpawnActions fa;
    posix_spawn_file_actions_addopen(&fa.a, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa.a, wr.fd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa.a, wr.fd, STDERR_FILENO);

    /* Tiến trình con mặc định thừa kế cách xử lý signal của cha,
     * điều này thường không mong muốn. Đoạn sau đặt lại
     */
    sigset_t none;
    sigset_t all;
    sigemptyset(&none);
    sigfillset(&all);

    SpawnAttr attr;
    posix_spawnattr_setsigmask(&attr.a, &none);     // con không chặn signal nào.
    posix_spawnattr_setsigdefault(&attr.a, &all);   // mọi signal về hành vi mặc định.
    posix_spawnattr_setpgroup(&attr.a, 0);          // con trở thành trưởng một process group mới. Nhờ đó sau này
                                                    // có thể kill cả con lẫn các cháu trong một lệnh.
    posix_spawnattr_setflags(&attr.a, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP); // bật ba thiết lập trên.

    std::vector<char*> args;
    for (const auto& s : argv) args.push_back(const_cast<char*>(s.c_str()));
    args.push_back(nullptr);

    // Tạo tiến trình con và chạy chương trình.
    pid_t pid = -1;

    /* Spawn tạo một tiến trình con mới và cho nó chạy một chương trình khác.
     * Ví dụ chương trình đang chạy và muốn gọi lệnh ping thì nó spawn một tiến trình
     * con chạy ping. Hai tiến trình sau đó chạy song song, cha không phải dừng lại chờ con.
     * 
     * Tham số:
     * + &pid        : Nơi nhận PID của tiến trình con vừa tạo
     * + args[0]     : Tên chương trình cần chạy, ví dụ "ping"
     * + &fa.a       : Danh sách file actions đã chuẩn bị
     * + &attr.a     : Các thuộc tính đã chuẩn bị
     * + args.data() : Mảng tham số dòng lệnh, kết thúc bằng nullptr
     * + environ     : Biến môi trường truyền cho con
     */
    const int err = posix_spawnp(&pid, args[0], &fa.a, &attr.a, args.data(), environ);
    if (err != 0) throw_errno(err, "spawn " + argv[0]);

    /* Khi spawn thì tiến trình con kế thừa toàn bộ file descriptor của parent,
     * bao gồm cả hai đầu pipe. Để tạo kênh truyền một chiều, mỗi bên cần đóng
     * đầu không cần dùng. Do đó, tiến trình cha cần đóng đầu ghi wr.
     * 
     * Tiến trình con đã đóng đầu ghi rd do cờ O_CLOEXEC
     */
    ::close(wr.release());

    // Lấy pidfd và đăng ký với event loop để kernel theo dõi
    const int pidfd = pidfd_open(pid);

    // Nếu không lấy được pidfd thì không thể theo dõi con nên cần kill con
    if (pidfd < 0) {
        const int e = errno;
        ::kill(-pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        throw_errno(e, "pidfd_open");
    }

    pid_    = pid;
    pidfd_  = pidfd;
    out_fd_ = rd.release();
    partial_.clear();

    EventLoop::instance().add(out_fd_, EPOLLIN, [this](std::uint32_t) { read_output(); });      // Trigger khi pipe có dữ liệu
    EventLoop::instance().add(pidfd_, EPOLLIN, [this](std::uint32_t) { on_pidfd_ready(); });    // Trigger khi tiến trình con kết thúc
}

void Process::kill(int signo) {
    /* PID âm nghĩa là gửi signal cho cả process group. Vì con là trưởng nhóm,
     * lệnh này tác động tới con và mọi cháu của nó.
     */
    if (running()) ::kill(-pid_, signo);
}

void Process::read_output() {
    char buf[kReadChunk];

    // Vòng lặp đọc liên tục cho tới khi hết dữ liệu.
    while (out_fd_ >= 0) {
        const ssize_t n = ::read(out_fd_, buf, sizeof buf); // read trả về số byte đọc được
        if (n < 0) {
            if (errno == EINTR) continue;   // bị signal ngắt giữa chừng, không phải lỗi thật, thử lại.
            if (errno == EAGAIN) return;    // pipe tạm hết dữ liệu (nhờ O_NONBLOCK). Thoát hàm, lần sau epoll gọi lại.

            // Lỗi khác thì ghi log và đóng pipe.
            SN_LOG_WARN("proc", "read output failed: %s pid=%d", log::errstr(errno).c_str(), static_cast<int>(pid_));
            close_output();
            return;
        }

        if (n == 0) {   // EOF
            // Đẩy nốt phần dở dang rồi đóng pipe.
            flush_partial();
            close_output();
            return;
        }

        /* Dữ liệu được đẩy vào bộ đệm partial_, rồi emit_lines tách ra các dòng hoàn chỉnh.
         * Cần bộ đệm vì dữ liệu đến theo từng khúc tuỳ ý và một dòng có thể bị chia ra hai lần đọc.
         */
        partial_.append(buf, static_cast<std::size_t>(n));
        emit_lines();
    }
}

// Dòng dài hơn kMaxLine bị cắt thành nhiều dòng, dù '\n' đến cùng lần read hay lần sau.
void Process::emit_lines() {
    for (;;) {
        // tìm ký tự xuống dòng trong bộ đệm
        std::string line;
        const std::size_t pos = partial_.find('\n');

        if (pos != std::string::npos && pos <= kMaxLine) { // Nhánh 1: có \n và dòng không quá dài.
            line = partial_.substr(0, pos); // cắt dòng ra (không lấy \n)
            partial_.erase(0, pos + 1);     // xoá nó khỏi bộ đệm
            if (!line.empty() && line.back() == '\r') line.pop_back();  // bỏ luôn \r ở cuối nếu có.
        } else if (partial_.size() >= kMaxLine) {          // Nhánh 2: bộ đệm đã đạt 1024 ký tự mà chưa có \n hợp lệ.
            line = partial_.substr(0, kMaxLine); // cắt 1024 ký tự thành một dòng.
            partial_.erase(0, kMaxLine);         // xoá nó khỏi bộ đệm
        } else {                                           // Nhánh 3: chưa đủ một dòng, thoát và chờ thêm dữ liệu.
            return;
        }
        if (on_output_) on_output_(line);
    }
}

// Khi con kết thúc mà dòng cuối không có \n, hàm này phát nốt phần đó.
void Process::flush_partial() {
    if (partial_.empty()) return;
    std::string line;

    // swap hoán đổi nội dung hai chuỗi: line nhận dữ liệu, partial_ thành rỗng, không tốn copy.
    line.swap(partial_);
    if (on_output_) on_output_(line);
}

// Gỡ pipe khỏi event loop và đóng nó
void Process::close_output() {
    if (out_fd_ < 0) return;
    EventLoop::instance().remove(out_fd_);
    ::close(out_fd_);
    out_fd_ = -1;
}

void Process::reap(ExitStatus& status) {
    siginfo_t info{};

    /* Tiến trình con chết xong vẫn để lại một bản ghi trong kernel (zombie)
     * cho tới khi cha hỏi “nó kết thúc thế nào?”. Việc hỏi này gọi là reap.
     */
    while (waitid(kPidfd, static_cast<id_t>(pidfd_), &info, WEXITED) < 0) {
        if (errno == EINTR) continue;   // Nếu bị ngắt (EINTR) thì thử lại.
        SN_LOG_ERR("proc", "waitid failed: %s pid=%d", log::errstr(errno).c_str(), static_cast<int>(pid_));
        status.exited = true;
        status.code   = -1;
        return;
    }

    // con tự thoát, khi đó si_status là exit code.
    status.exited = info.si_code == CLD_EXITED;
    status.code   = info.si_status;
}

void Process::on_pidfd_ready() {

    // Con đã chết nhưng trong pipe có thể còn dữ liệu chưa đọc. Code đọc nốt, phát phần dở dang, rồi đóng.
    read_output();
    flush_partial();
    close_output();

    // Dòng này dọn các tiến trình cháu còn sót trong group.
    ::kill(-pid_, SIGKILL);

    // Code thu kết quả, dọn pidfd, đặt lại trạng thái, rồi mới gọi callback.
    ExitStatus st;
    reap(st);

    EventLoop::instance().remove(pidfd_);
    ::close(pidfd_);
    pidfd_ = -1;
    pid_   = -1;

    if (on_exit_) on_exit_(st);
}

} // namespace sensornode
