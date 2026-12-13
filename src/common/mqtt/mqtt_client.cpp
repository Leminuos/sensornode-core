#include "common/mqtt/mqtt_client.h"
#include "common/core/event_loop.h"
#include "common/core/log.h"

#include <mosquitto.h>
#include <sys/epoll.h>

#include <algorithm>
#include <stdexcept>

namespace sensornode {

namespace {

constexpr std::chrono::seconds kMiscPeriod{1};

struct LibMosquitto {
    LibMosquitto()  { mosquitto_lib_init(); }
    ~LibMosquitto() { mosquitto_lib_cleanup(); }
};

void ensure_lib_init() {
    static LibMosquitto lib;
}

} // namespace

// Tạo handle mosquitto và đăng ký callback
MqttClient::MqttClient(Options opts)
    : opts_(std::move(opts)),
      backoff_(opts_.min_backoff),
      misc_timer_([this](std::uint64_t) { on_misc_tick(); }),
      reconnect_timer_([this](std::uint64_t) { try_connect(); }) {

    /* Hàm này đảm bảo chỉ khởi tạo một mosquitto duy nhất ở lần gọi đầu tiên
     * và bị huỷ khi destructor.
     */
    ensure_lib_init();

    /* mosquitto_new tạo handle, tức đối tượng client của thư viện, với ba tham số:
     * + id: tên client. Nếu để trống thì truyền nullptr để thư viện tự sinh tên ngẫu nhiên.
     * + true: clean session, broker không lưu trạng thái cũ của client.
     * + this: con trỏ userdata. Thư viện sẽ đưa con trỏ này cho mọi callback.
     */
    const char* id = opts_.client_id.empty() ? nullptr : opts_.client_id.c_str();
    mosq_ = mosquitto_new(id, true, this);
    if (!mosq_) throw std::runtime_error("mosquitto_new failed");

    /* Bốn dòng sau đăng ký callback cho bốn sự kiện:
     * + Kết nối thành công
     * + Mất kết nối
     * + Có tin nhắn đến
     * + Tin đã gửi xong
     */
    mosquitto_connect_callback_set(mosq_, &MqttClient::handle_connect);
    mosquitto_disconnect_callback_set(mosq_, &MqttClient::handle_disconnect);
    mosquitto_message_callback_set(mosq_, &MqttClient::handle_message);
    mosquitto_publish_callback_set(mosq_, &MqttClient::handle_publish);

    // Đăng ký Last Will với QoS 1 và retain
    if (!opts_.will_topic.empty()) {
        const int rc = mosquitto_will_set(mosq_, opts_.will_topic.c_str(),
                                          static_cast<int>(opts_.will_payload.size()),
                                          opts_.will_payload.data(), 1, true);
        if (rc != MOSQ_ERR_SUCCESS) {
            /* Tự mosquitto_destroy trước khi throw, vì khi constructor ném exception
             * thì destructor không được gọi và handle sẽ bị leak.
             */
            mosquitto_destroy(mosq_);
            throw std::runtime_error(std::string("mosquitto_will_set: ") + mosquitto_strerror(rc));
        }
    }
}

// Gỡ socket khỏi epoll trước khi mosquitto_destroy() close nó.
MqttClient::~MqttClient() {
    stop();
    detach_socket();
    mosquitto_destroy(mosq_);
}

// Bật timer keepalive và kết nối lần đầu
void MqttClient::start() {
    if (started_) return;
    started_ = true;
    misc_timer_.start_periodic(kMiscPeriod);
    try_connect();
}

// Ngừng reconnect và ngắt kết nối
void MqttClient::stop() {
    if (!started_ || stopping_) return;
    stopping_ = true;
    reconnect_timer_.stop();
    misc_timer_.stop();

    if (connected_) {
        // Tự publish will vì broker bỏ will khi client gửi DISCONNECT.
        if (!opts_.will_topic.empty()) {
            publish(opts_.will_topic, opts_.will_payload, 1, true);
        }

        mosquitto_disconnect(mosq_);
    }
    detach_socket();
    connected_ = false;
}

// Đổi broker khi đang chạy
void MqttClient::set_broker(const std::string& host, int port) {
    if (host == opts_.host && port == opts_.port) return;
    opts_.host = host;
    opts_.port = port;
    host_set_  = false;
    backoff_   = opts_.min_backoff;
    if (!started_ || stopping_) return;

    const bool was_connected = connected_;
    reconnect_timer_.stop();
    detach_socket();
    connected_ = false;
    if (was_connected && on_disconnect_) on_disconnect_("broker changed", std::chrono::seconds(0));
    try_connect();
}

// Gửi một message
bool MqttClient::publish(const std::string& topic, std::string_view payload, int qos, bool retain, int* mid) {
    if (!connected_) return false;

    /* mid (message id) là tham số đầu ra. Thư viện ghi vào đó mã số của tin,
     * sau này handle_publish báo lại đúng mã này khi tin gửi xong.
     */
    const int rc = mosquitto_publish(mosq_, mid, topic.c_str(),
                                     static_cast<int>(payload.size()),
                                     payload.data(), qos, retain);

    update_events();
    return rc == MOSQ_ERR_SUCCESS;
}

// Dăng ký topic kèm qos
void MqttClient::subscribe(std::string topic, int qos) {

    /* Chỉ lưu vào danh sách subscriptions_
     * Việc subscribe thật diễn ra trong handle_connect, vì với clean session mỗi
     * lần kết nối lại là broker quên hết và phải subscribe lại toàn bộ.
     */
    subscriptions_.emplace_back(std::move(topic), qos);
}

// Gửi lại SUBSCRIBE khi đang kết nối, broker sẽ gửi lại retained message của topic.
bool MqttClient::resubscribe(const std::string& topic, int qos) {
    if (!connected_) return false;
    const int rc = mosquitto_subscribe(mosq_, nullptr, topic.c_str(), qos);
    if (rc != MOSQ_ERR_SUCCESS) {
        SN_LOG_ERR("mqtt", "subscribe failed: %s topic=%s", mosquitto_strerror(rc), topic.c_str());
        return false;
    }
    update_events();
    return true;
}

void MqttClient::try_connect() {
    if (stopping_) return;

    /* Lần đầu dùng connect_async kèm host và port.
     * Các lần sau thư viện đã nhớ địa chỉ nên dùng reconnect_async.
     */
    const int rc = host_set_
        ? mosquitto_reconnect_async(mosq_)
        : mosquitto_connect_async(mosq_, opts_.host.c_str(), opts_.port, opts_.keepalive);

    // Cấu hình sai (host hoặc port vô nghĩa). Thử lại cũng vô ích nên ném exception.
    if (rc == MOSQ_ERR_INVAL) {
        throw std::invalid_argument("MqttClient: invalid host/port/keepalive");
    }
    host_set_ = true;

    // Lỗi khác (mất mạng, DNS lỗi...): gọi schedule_reconnect để hẹn giờ thử lại.
    if (rc != MOSQ_ERR_SUCCESS) {
        schedule_reconnect(mosquitto_strerror(rc));
        return;
    }

    attach_socket();
}

// Đăng ký socket mới của thư viện với event loop.
void MqttClient::attach_socket() {
    fd_ = mosquitto_socket(mosq_);
    if (fd_ < 0) return;

    events_ = EPOLLIN | (mosquitto_want_write(mosq_) ? EPOLLOUT : 0u);
    EventLoop::instance().add(fd_, events_, [this](std::uint32_t ev) { on_socket_ready(ev); });
}

// Gỡ socket khỏi event loop
void MqttClient::detach_socket() {
    if (fd_ < 0) return; // kernel có thể tự gỡ nếu socket đã bị close.
    EventLoop::instance().remove(fd_);
    fd_     = -1;
    events_ = 0;
}

// Cập nhật epoll sau mỗi lần gọi vào thư viện vì hàng đợi gửi có thể đã thay đổi.
void MqttClient::update_events() {
    if (fd_ < 0) return;

    /* Socket ở đây là non-blocking. Khi thư viện muốn gửi một gói tin, có hai khả năng:
     * + Kernel nhận hết dữ liệu ngay. Không còn gì phải làm.
     * + Bộ đệm gửi của kernel đầy (mạng chậm, gói lớn) và chỉ ghi được một phần.
     *   Phần còn lại nằm trong hàng đợi gửi của thư viện, chờ lúc socket ghi được tiếp.
     * 
     * Ở trường hợp thứ hai, chương trình cần epoll báo socket ghi được rồi (EPOLLOUT) để gửi nốt.
     * Nhưng khi hàng đợi đã rỗng thì phải tắt EPOLLOUT đi vì socket rảnh gần như lúc nào cũng
     * ghi được và epoll sẽ báo liên tục, làm chương trình loop vô ích.
     */
    const std::uint32_t want = EPOLLIN | (mosquitto_want_write(mosq_) ? EPOLLOUT : 0u);
    if (want != events_) {
        EventLoop::instance().modify(fd_, want);
        events_ = want;
    }
}

// Chuyển sự kiện epoll cho thư viện, lỗi được báo qua disconnect_callback.
void MqttClient::on_socket_ready(std::uint32_t revents) {
    if (revents & (EPOLLIN | EPOLLERR | EPOLLHUP)) {
        mosquitto_loop_read(mosq_, 1);
    }
    if (fd_ >= 0 && (revents & EPOLLOUT)) {
        mosquitto_loop_write(mosq_, 1);
    }
    update_events();
}

// Định kỳ gửi keepalive, báo cho broker biết client vẫn còn sống.
void MqttClient::on_misc_tick() {
    if (fd_ < 0) return;
    mosquitto_loop_misc(mosq_);
    update_events();
}

void MqttClient::schedule_reconnect(const char* reason) {
    const auto delay = backoff_;

    /* Mỗi lần thất bại thì thời gian chờ nhân đôi (ví dụ 1s, 2s, 4s, 8s...)
     * nhưng không vượt max_backoff.
     */
    backoff_ = std::min(backoff_ * 2, opts_.max_backoff);
    reconnect_timer_.start_oneshot(delay);
    if (on_disconnect_) on_disconnect_(reason, delay);
}

void MqttClient::handle_connect(mosquitto*, void* self, int rc) {

    // self chính là con trỏ this đã truyền cho mosquitto_new.
    auto* c = static_cast<MqttClient*>(self);

    // broker từ chối (sai mật khẩu, không có quyền...)
    if (rc != 0) {
        // lưu mã lỗi vào connack_ để handle_disconnect báo đúng lý do.
        c->connack_ = rc;
        return;
    }

    c->connected_ = true;
    c->backoff_   = c->opts_.min_backoff;

    // subscribe toàn bộ danh sách đã lưu
    for (const auto& [topic, qos] : c->subscriptions_) {
        const int src = mosquitto_subscribe(c->mosq_, nullptr, topic.c_str(), qos);
        if (src != MOSQ_ERR_SUCCESS) {
            SN_LOG_ERR("mqtt", "subscribe failed: %s topic=%s", mosquitto_strerror(src), topic.c_str());
        }
    }
    c->update_events();

    if (c->on_connect_) c->on_connect_();
}

void MqttClient::handle_message(mosquitto*, void* self, const mosquitto_message* msg) {
    auto* c = static_cast<MqttClient*>(self);
    if (!c->on_message_) return;

    const std::string_view payload(static_cast<const char*>(msg->payload),
                                   static_cast<std::size_t>(msg->payloadlen));
    c->on_message_(msg->topic, payload, msg->retain);
}

void MqttClient::handle_publish(mosquitto*, void* self, int mid) {
    auto* c = static_cast<MqttClient*>(self);
    if (c->on_publish_) c->on_publish_(mid);
}

void MqttClient::handle_disconnect(mosquitto*, void* self, int rc) {
    auto* c = static_cast<MqttClient*>(self);

    /* Nếu trước đó broker từ chối kết nối thì lấy lý do từ chối.
     * Nếu rc là thành công thì đây là ngắt chủ động, lý do là disconnected.
     * Còn lại thì lấy thông báo lỗi mạng.
     */
    const char* reason = c->connack_ != 0 ? mosquitto_connack_string(c->connack_)
                       : rc == MOSQ_ERR_SUCCESS ? "disconnected"
                       : mosquitto_strerror(rc);
    c->connack_   = 0;
    c->connected_ = false;
    c->detach_socket();

    if (c->stopping_) return;
    c->schedule_reconnect(reason);
}

} // namespace sensornode
