#pragma once

#include "common/core/timer.h"
#include "common/wpa/wpa_client.h"
#include "webd/error.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <vector>

namespace sensornode::web {

class Wifi {
public:
    using ResultHandler = std::function<void(const nlohmann::json& result, WebError error)>;
    using StatusHandler = std::function<void(const nlohmann::json& status)>;

    Wifi();

    void start() { wpa_.start(); } // kết nối tới wpa_supplicant
    bool available() const noexcept { return wpa_.connected(); }

    void status(StatusHandler on_status);

    void scan(ResultHandler on_result);
    void connect(const std::string& ssid, const std::string& psk, bool hidden, ResultHandler on_result);
    void forget(ResultHandler on_result);

private:
    /**
     * Mỗi lúc chỉ chạy một thao tác scan, connect hoặc forget. Hai state chờ event của
     * wpa_supplicant là scanning và waiting_connected, các state khác chờ reply của một lệnh.
     */
    enum class State {
        idle,
        scanning,           // đã gửi SCAN, chờ CTRL-EVENT-SCAN-RESULTS
        reading_scan,       // chờ reply SCAN_RESULTS
        finding_network,    // LIST_NETWORKS: SSID đã có trong cấu hình chưa
        adding_network,     // ADD_NETWORK
        configuring,        // SET_NETWORK ssid, scan_ssid, key_mgmt, psk
        selecting,          // SELECT_NETWORK
        waiting_connected,  // chờ CTRL-EVENT-CONNECTED hoặc báo sai mật khẩu
        saving,             // đã kết nối: ENABLE_NETWORK all, SAVE_CONFIG
        restoring,          // kết nối thất bại: gỡ network vừa thêm, quay lại mạng cũ
        forgetting,         // STATUS, REMOVE_NETWORK, SAVE_CONFIG
    };

    // Mạng người dùng muốn kết nối.
    struct Target {
        std::string ssid;               // chuỗi byte thật, chưa escape
        std::string psk;                // rỗng là mạng mở
        bool        hidden = false;     // true thì probe theo SSID để tìm cả AP ẩn
        int         id     = -1;        // network id trong wpa_supplicant
        bool        added  = false;     // id do ADD_NETWORK tạo ra, thất bại thì phải gỡ
        std::vector<std::string> settings;  // các lệnh SET_NETWORK chưa gửi
    };

    static const char* state_name(State state);

    bool begin(ResultHandler& on_result);
    void enter(State next);
    void finish(const nlohmann::json& result = nlohmann::json::object(), WebError error = WebError::none);

    void on_event(const std::string& event);
    void on_timeout();

    void read_scan_results();

    void find_network();
    void add_network();
    void configure();
    void send_next_setting();
    void select();
    void wait_connected();
    void save_config();
    void restore(WebError error);

    void remove_network(const std::string& id);

    WpaClient     wpa_;             // kênh nói chuyện với wpa_supplicant
    Timer         timeout_timer_;   // giới hạn thời gian của scanning và waiting_connected
    State         state_ = State::idle;
    ResultHandler on_result_;       // callback của thao tác đang chạy
    Target        target_;          // chỉ dùng khi đang connect
    std::string   current_ssid_;    // SSID đang kết nối
};

} // namespace sensornode::web
