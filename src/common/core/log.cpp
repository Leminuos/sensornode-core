/* 
 * Logger dùng chung cho các daemon.
 *
 * Cấu trúc dòng:
 *   <prefix><component>: <sự kiện>[: <nguyên nhân>] [key=value ...] [src=<file>:<line>]
 *
 * Prefix phụ thuộc stderr đang nối tới đâu:
 *   terminal : 2026-10-19 10:02:11.482 [  123.456] W mqtt: connect failed: ... src=mqtt_client.cpp:142
 *   journald : <4>mqtt: connect failed: ... src=mqtt_client.cpp:142
 * 
 */

#include "common/core/log.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace sensornode::log {

namespace {

constexpr std::size_t kMaxLine = 1024;

struct State {
    Level max     = Level::info;    // Mức log chi tiết nhất được phép in
    bool  journal = false;          // Cho biết có đang ghi vào journald không.
};

State g_state;

/* Buffer cố định 1024 byte trên stack để ghép prefix, component, nội dung
 * và hậu tố src= thành một dòng hoàn chỉnh. Nội dung quá dài sẽ bị cắt,
 * nhưng luôn chừa chỗ cho hậu tố, dấu ... báo bị cắt, và \n.
 * 
 * > Vì sao cần sử dụng LineBuffer mà không dùng std::string?
 * > Logger thường được gọi đúng lúc hệ thống đang gặp sự cố, ví dụ khi thiếu
 * > bộ nhớ. Buffer trên stack không cấp phát heap nên không thể thất bại vì
 * > bad_alloc và cũng nhanh hơn. 
 */
class LineBuffer {
public:
    /* __attribute__((format(printf, M, N))) là thuộc tính của  GCC/Clang.
     * Nó báo compiler rằng tham số thứ M là chuỗi định dạng kiểu printf
     * và các tham số cần kiểm tra bắt đầu từ vị trí N
     */
    void append(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void vappend(const char* fmt, va_list ap) __attribute__((format(printf, 2, 0)));
    void sanitize_from(std::size_t pos);
    void finish(const char* suffix);

    std::size_t size() const { return len_; }
    const char* data() const { return buf_; }

private:
    static constexpr std::size_t kSuffixRoom = 128; // dành cho "..." + " src=file:line" + "
    static constexpr std::size_t kCapacity   = kMaxLine - kSuffixRoom; // dành cho prefix + nội dung

    char        buf_[kMaxLine];
    std::size_t len_       = 0;     // số byte đã dũng
    bool        truncated_ = false; // đã bị cắt chưa
};

/* Nối thêm chuỗi định dạng kiểu printf vào buffer. Nếu không đủ chỗ thì ghi tới đâu hay
 * tới đó rồi đánh dấu là bị cắt.
 */
void LineBuffer::append(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vappend(fmt, ap);
    va_end(ap);
}

void LineBuffer::vappend(const char* fmt, va_list ap) {
    if (truncated_) return; // đã cắt -> bỏ qua mọi thứ sau đó

    const std::size_t room = kCapacity - len_;
    const int n = std::vsnprintf(buf_ + len_, room + 1, fmt, ap);
    if (n < 0) return;      // lỗi định dạng

    // vsnprintf trả về độ dài lẽ ra cần, không phải số byte đã ghi.
    if (static_cast<std::size_t>(n) > room) {
        len_       = kCapacity;
        truncated_ = true;
    } else {
        len_ += static_cast<std::size_t>(n);
    }
}

/* Thay ký tự điều khiển trong phần nội dung bằng ?, để một dòng log luôn là một dòng.
 *
 * > 0x00–0x1F là ký tự điều khiển: \n, \r, \t, ESC (0x1B)…; 0x7F là DEL.
 * 
 * > Vì sao cần? Giả sử một SSID là "abc\n<3>main: fatal" và được log thẳng ra. journald
 * > sẽ thấy hai dòng và dòng thứ hai giả làm lỗi mức err. Đây là kiểu tấn công log injection.
 * > Ký tự ESC còn có thể điều khiển terminal, ví dụ đổi màu hoặc xoá màn hình.
 */
void LineBuffer::sanitize_from(std::size_t pos) {
    for (std::size_t i = pos; i < len_; ++i) {
        const auto c = static_cast<unsigned char>(buf_[i]);
        if (c < 0x20 || c == 0x7f) buf_[i] = '?';
    }
}

// Bổ sung log: thêm ... nếu bị cắt, thêm hậu tố src=..., rồi \n.
void LineBuffer::finish(const char* suffix) {
    const auto put = [this](const char* text, std::size_t max_len) {
        const std::size_t count = std::min(std::strlen(text), max_len);
        std::memcpy(buf_ + len_, text, count);
        len_ += count;
    };

    if (truncated_) put("...", 3);
    put(suffix, kSuffixRoom - 3 - 1);
    buf_[len_++] = '\n';
}

char level_letter(Level level) {
    switch (level) {
    case Level::err:     return 'E';
    case Level::warning: return 'W';
    case Level::notice:  return 'N';
    case Level::info:    return 'I';
    case Level::debug:   return 'D';
    }
    return '?';
}

/* Mức nào thì kèm src=file:line.
 * + err/warning: cần biết lỗi phát sinh ở đâu trong code.
 * + debug: đang gỡ lỗi nên cần vị trí.
 */
bool shows_source(Level level) {
    return level == Level::err || level == Level::warning || level == Level::debug;
}

/* Hàm chỉ lấy phần log sau dấu "/" cuối cùng
 * Ví dụ: /home/pei/workspace/.../common/mqtt_client.cpp -> mqtt_client.cpp
 */
const char* basename_of(const char* path) {
    const char* slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// Hàm giúp xác định stderr có đang nối thẳng vào journald hay không để chọn định dạng prefix
bool stderr_is_journal() {
    const char* env = std::getenv("JOURNAL_STREAM");
    if (!env) return false;

    unsigned long long dev = 0;
    unsigned long long ino = 0;
    if (std::sscanf(env, "%llu:%llu", &dev, &ino) != 2) return false;

    struct stat st{};
    if (fstat(STDERR_FILENO, &st) < 0) return false;
    return st.st_dev == dev && st.st_ino == ino;
}

/* Hàm in hai loại thời gian: giờ thực để biết sự kiện xảy ra lúc nào và giờ monotonic
 * để đo khoảng cách giữa các sự kiện.
 */
void append_timestamp(LineBuffer& line) {
    timespec wall{};
    timespec mono{};
    clock_gettime(CLOCK_REALTIME, &wall);
    clock_gettime(CLOCK_MONOTONIC, &mono);

    tm local{};
    localtime_r(&wall.tv_sec, &local);

    line.append("%04d-%02d-%02d %02d:%02d:%02d.%03ld [%6lld.%03ld] ",
             local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec,
             wall.tv_nsec / 1000000,
             static_cast<long long>(mono.tv_sec), mono.tv_nsec / 1000000);
}

// Chọn tiền tố theo đầu ra.
void append_prefix(LineBuffer& line, Level level) {
    if (g_state.journal) {  // journald: <4>
        line.append("<%d>", static_cast<int>(level));
        return;
    }
    append_timestamp(line);
    line.append("%c ", level_letter(level));  // terminal: 2026-... [ 12.3] W
}

// Ghi toàn bộ buffer xuống fd
void write_all(int fd, const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t written = ::write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR) continue;
            return;
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
}

} // namespace

// Cấu hình logger lúc khởi động: phát hiện journald và đọc mức log từ biến môi trường 
void init() {
    g_state.journal = stderr_is_journal();

    const char* env = std::getenv("SENSORNODE_LOG_LEVEL");
    if (!env) return;

    Level level;
    if (parse_level(env, level)) {
        g_state.max = level;
    } else {
        SN_LOG_WARN("log", "invalid level ignored env=SENSORNODE_LOG_LEVEL value=%s using=%s",
                    quote(env).c_str(), level_name(g_state.max));
    }
}

void set_level(Level max) { g_state.max = max; }

Level level() { return g_state.max; }

bool enabled(Level level) {
    return static_cast<int>(level) <= static_cast<int>(g_state.max);
}

const char* level_name(Level level) {
    switch (level) {
    case Level::err:     return "err";
    case Level::warning: return "warning";
    case Level::notice:  return "notice";
    case Level::info:    return "info";
    case Level::debug:   return "debug";
    }
    return "unknown";
}

bool parse_level(std::string_view name, Level& out) {
    for (const Level level : {Level::err, Level::warning, Level::notice, Level::info, Level::debug}) {
        if (name == level_name(level)) {
            out = level;
            return true;
        }
    }
    return false;
}

// Dựng một dòng log hoàn chỉnh rồi ghi ra stderr bằng một lần write. 
void write(Level level, const char* component, const char* file, int source_line, const char* fmt, ...) {
    const int saved_errno = errno;

    LineBuffer buffer;
    append_prefix(buffer, level);
    buffer.append("%s: ", component);

    const std::size_t body = buffer.size();
    va_list ap;
    va_start(ap, fmt);
    buffer.vappend(fmt, ap);
    va_end(ap);
    buffer.sanitize_from(body);

    char src[96] = "";
    if (shows_source(level)) {
        std::snprintf(src, sizeof src, " src=%s:%d", basename_of(file), source_line);
    }
    buffer.finish(src);

    write_all(STDERR_FILENO, buffer.data(), buffer.size());
    errno = saved_errno;
}

/* Biến một chuỗi lấy từ bên ngoài thành một giá trị nằm gọn trong dấu ngoặc kép
 * để chuỗi đó không thể phá vỡ cấu trúc dòng log.
 */
std::string quote(std::string_view text, std::size_t max_len) {
    const bool cut = text.size() > max_len;
    if (cut) text = text.substr(0, max_len);

    std::string out;
    out.reserve(text.size() + 8);
    out += '"';
    for (const char ch : text) {
        switch (ch) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default: {
            const auto byte = static_cast<unsigned char>(ch);
            if (byte < 0x20 || byte == 0x7f) {
                char hex[5];
                std::snprintf(hex, sizeof hex, "\\x%02x", byte);
                out += hex;
            } else {
                out += ch;
            }
        }
        }
    }
    if (cut) out += "...";
    out += '"';
    return out;
}

std::string errstr(int err) {
    std::string out = std::strerror(err);
    out += " (";

#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 32))
    const char* name = strerrorname_np(err);
    out += name ? name : "errno " + std::to_string(err);
#else
    out += "errno " + std::to_string(err);
#endif
    out += ')';
    return out;
}

} // namespace sensornode::log
