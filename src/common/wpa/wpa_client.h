#pragma once

#include "common/core/timer.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace sensornode {

/* WpaClient giúp daemon điều khiển WiFi bằng cách nói chuyện với wpa_supplicant,
 * chương trình quản lý kết nối WiFi trên Linux.
 *
 * Nó làm việc mà wpa_cli vẫn làm, nhưng bất đồng bộ và chạy trong EventLoop của daemon.
 */
class WpaClient {
public:
    // replied là false khi timeout hoặc mất kết nối, lúc đó reply là lý do lỗi.
    using ReplyHandler = std::function<void(bool replied, const std::string& reply)>;
    using EventHandler = std::function<void(const std::string& event)>;

    /* local_dir: thư mục để client tạo socket của riêng mình
     * ctrl_path: socket của interface.
     */
    explicit WpaClient(std::string local_dir, std::string ctrl_path = "/run/wpa_supplicant/wlan0");
    ~WpaClient();

    WpaClient(const WpaClient&) = delete;
    WpaClient& operator=(const WpaClient&) = delete;

    void set_event_handler(EventHandler handler) { on_event_ = std::move(handler); }
    void start();

    bool connected() const noexcept { return cmd_fd_ >= 0 && ev_fd_ >= 0; }   // cả socket lệnh và socket sự kiện đã mở

    void request(std::string cmd, ReplyHandler on_reply, std::chrono::milliseconds timeout = std::chrono::seconds(3));

private:
    struct Pending {
        std::string              cmd;
        ReplyHandler             on_reply;
        std::chrono::milliseconds timeout;
    };

    int  open_socket(std::string& local);
    void close_socket(int& fd, std::string& local);
    void try_open();
    void lost(const char* why);
    void send_next();
    void finish(bool replied, const std::string& reply);
    void on_cmd_readable();
    void on_event_readable();
    std::string ctrl_path_;         // Socket của wpa_supplicant, ví dụ /run/wpa_supplicant/wlan0
    std::string local_dir_;         // Thư mục để client tạo file socket riêng
    int         cmd_fd_ = -1;       // Socket lệnh
    int         ev_fd_  = -1;       // Socket sự kiện
    std::string cmd_local_;         // Đường dẫn file socket lệnh
    std::string ev_local_;          // đường dẫn file socket sự kiện
    bool        busy_   = false;    // Cờ báo đang có lệnh đã gửi và đang trờ reply
    bool        warned_ = false;
    std::deque<Pending> queue_;     // Hàng đợi lệnh
    Timer       retry_timer_;
    Timer       timeout_timer_;
    Timer       ping_timer_;
    EventHandler on_event_;
};

} // namespace sensornode
