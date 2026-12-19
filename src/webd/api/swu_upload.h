#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace sensornode::web {

/**
 * File .swu đang nhận từ trình duyệt. Giữ lại phần đầu file để đọc version mà không phải mở lại file.
 */
class SwuFile {
public:
    SwuFile(std::string path, std::int64_t expected_size);
    ~SwuFile();

    SwuFile(const SwuFile&) = delete;
    SwuFile& operator=(const SwuFile&) = delete;

    bool open();
    bool write(const char* data, std::size_t size);

    /**
     * Đóng file sau khi kiểm tra đã nhận đủ và đã ghi xuống đĩa. false thì file đã bị xoá.
     */
    bool finish();
    void discard();

    const std::string& path() const noexcept { return path_; }
    std::int64_t size() const noexcept { return size_; }
    std::int64_t expected_size() const noexcept { return expected_size_; }

    /**
     * Version trong sw-description. Rỗng khi file không phải .swu, "?" khi không tìm thấy version.
     */
    std::string version() const;

private:
    int          fd_ = -1;
    std::string  path_;
    std::string  head_;  // phần đầu file, chứa sw-description
    std::int64_t size_ = 0;
    std::int64_t expected_size_;
};

/**
 * Kiểm tra version đọc từ file trước khi gửi cho otad: bắt đầu bằng chữ số, chỉ có chữ, số và .+_~-
 */
bool valid_swu_version(const std::string& version);

} // namespace sensornode::web
