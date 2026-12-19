#include "webd/api/swu_upload.h"

#include "common/core/log.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace sensornode::web {

namespace {

constexpr std::size_t kHeadSize = 64 * 1024;  // đủ chứa sw-description

/**
 * File .swu là archive cpio định dạng newc, entry đầu tiên bắt buộc là sw-description.
 * Mỗi entry bắt đầu bằng header 110 byte ASCII, các số là hex 8 ký tự:
 *
 *      offset  độ dài  trường
 *      0       6       magic 070701
 *      54      8       filesize
 *      94      8       namesize (tính cả byte 0 cuối tên)
 *      110     ...     tên file, padding tới bội số của 4, rồi tới dữ liệu
 */
std::string swu_version(const std::string& head) {
    if (head.size() < 110 || head.compare(0, 6, "070701") != 0) return {};

    const auto hex_field = [&](std::size_t offset) {
        return std::strtoul(head.substr(offset, 8).c_str(), nullptr, 16);
    };

    const std::size_t size = hex_field(54), namesize = hex_field(94);
    if (namesize < 1 || head.compare(110, namesize - 1, "sw-description") != 0) return {};
    const std::size_t data_offset = (110 + namesize + 3) / 4 * 4;

    if (data_offset >= head.size()) return {};
    const std::string description = head.substr(data_offset, size);

    const auto key = description.find("version");
    if (key == std::string::npos) return "?";
    const auto open_quote  = description.find('"', key);
    const auto close_quote = open_quote == std::string::npos ? open_quote : description.find('"', open_quote + 1);
    if (close_quote == std::string::npos) return "?";
    return description.substr(open_quote + 1, close_quote - open_quote - 1);
}

} // namespace

SwuFile::SwuFile(std::string path, std::int64_t expected_size)
    : path_(std::move(path)), expected_size_(expected_size) {}

SwuFile::~SwuFile() {
    if (fd_ >= 0) ::close(fd_);
}

bool SwuFile::open() {
    fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    if (fd_ < 0) {
        SN_LOG_ERR("api", "cannot create upload file: %s path=%s", log::errstr(errno).c_str(), path_.c_str());
        return false;
    }
    return true;
}

bool SwuFile::write(const char* data, std::size_t size) {
    if (head_.size() < kHeadSize) head_.append(data, std::min(size, kHeadSize - head_.size()));
    while (size > 0) {
        const ssize_t written = ::write(fd_, data, size);
        if (written < 0) {
            if (errno == EINTR) continue;
            SN_LOG_ERR("api", "upload write failed: %s", log::errstr(errno).c_str());
            return false;
        }
        data += written;
        size -= static_cast<std::size_t>(written);
        size_ += written;
    }
    return true;
}

bool SwuFile::finish() {
    if (size_ != expected_size_ || ::fsync(fd_) != 0) {
        discard();
        return false;
    }
    ::close(fd_);
    fd_ = -1;
    return true;
}

void SwuFile::discard() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    ::unlink(path_.c_str());
}

std::string SwuFile::version() const {
    return swu_version(head_);
}

bool valid_swu_version(const std::string& version) {
    if (version.empty() || version.size() > 64) return false;
    if (!std::isdigit(static_cast<unsigned char>(version.front()))) return false;
    return std::all_of(version.begin(), version.end(),
                       [](unsigned char ch) { return std::isalnum(ch) || std::strchr(".+_~-", ch); });
}

} // namespace sensornode::web
