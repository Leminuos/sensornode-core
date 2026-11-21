#include "common/atomic_file.h"

#include "common/log.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

namespace sensornode {

/* Cách ghi file thông thường là mở file đích, xoá nội dung cũ rồi ghi nội dung mới.
 * Nếu chương trình bị crash hoặc mất điện giữa chừng, file sẽ rỗng hoặc chỉ có một
 * nửa. Một tiến trình khác đọc file đúng lúc đó cũng thấy dữ liệu dở dang. Với file
 * cấu hình hay file trạng thái của thiết bị, hậu quả có thể là lần khởi động sau 
 * không chạy được.
 * 
 * Cách khắc phục là ghi vào một file tạm, đảm bảo dữ liệu đã xuống đĩa, rồi đổi tên
 * file tạm thành file đích.
 * 
 * Trên Linux, đổi tên là thao tác atomic: nó xảy ra trọn vẹn hoặc không xảy ra.
 */

bool write_file_atomic(const std::string& path, std::string_view text, std::string& error) {
    /* File tạm nằm cùng thư mục với file đích, vì rename chỉ atomic
     * khi hai file cùng một filesystem và cùng thư mục là cách duy
     * nhất đảm bảo điều này.
     */
    const std::string tmp = path + ".tmp";

    /* Mở file tạm:
     * + O_WRONLY   : Mở chỉ để ghi
     * + O_CREAT    : Tạo file nếu chưa có
     * + O_TRUNC    : Nếu đã có thì xoá sạch nội dung (dọn file tạm còn sót từ lần ghi dở trước)
     * + O_CLOEXEC  : Tự đóng trong tiến trình con, như ở các file trước
     **/
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        error = log::errstr(errno);
        return false;
    }

    /*
     * Ghi đủ toàn bộ nội dung rồi fsync để dữ liệu thật sự nằm trên disk trước khi rename.
     * Thiếu fsync thì sau mất điện có thể thấy tên file mới nhưng nội dung rỗng.
     * Lưu errno ngay vì close() có thể ghi đè nó.
     */
    const bool written = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && ::fsync(fd) == 0;
    const int  err     = errno;
    ::close(fd);

    if (!written || std::rename(tmp.c_str(), path.c_str()) != 0) {
        error = log::errstr(written ? errno : err);
        ::unlink(tmp.c_str());  // xóa file tạm
        return false;
    }
    return true;
}

} // namespace sensornode
