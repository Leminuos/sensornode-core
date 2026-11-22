#pragma once

#include "common/core/timer.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct mosquitto;
struct mosquitto_message;

namespace sensornode {

class EventLoop;

class MqttClient {
public:
    struct Options {
        std::string host;
        int         port      = 1883;
        std::string client_id;
        int         keepalive = 30;     // giây

        // Last Will (QoS 1, retained)
        std::string will_topic;
        std::string will_payload;

        std::chrono::seconds min_backoff{1};
        std::chrono::seconds max_backoff{60};
    };

    using ConnectHandler    = std::function<void()>;
    using DisconnectHandler = std::function<void(const char* reason, std::chrono::seconds retry_in)>;
    using MessageHandler    = std::function<void(const std::string& topic, std::string_view payload, bool retained)>;
    using PublishHandler    = std::function<void(int mid)>;

    MqttClient(EventLoop& loop, Options opts);
    ~MqttClient();

    MqttClient(const MqttClient&) = delete;
    MqttClient& operator=(const MqttClient&) = delete;

    void on_connect(ConnectHandler handler)       { on_connect_ = std::move(handler); }
    void on_disconnect(DisconnectHandler handler) { on_disconnect_ = std::move(handler); }
    void on_message(MessageHandler handler)       { on_message_ = std::move(handler); }
    void on_publish(PublishHandler handler)       { on_publish_ = std::move(handler); }

    void start();
    void stop();

    bool publish(const std::string& topic, std::string_view payload, int qos, bool retain, int* mid = nullptr);
    void subscribe(std::string topic, int qos);
    bool resubscribe(const std::string& topic, int qos);

    void set_broker(const std::string& host, int port);

    bool connected() const noexcept { return connected_; }
    const std::string& host() const noexcept { return opts_.host; }
    int port() const noexcept { return opts_.port; }

private:
    static void handle_connect(mosquitto*, void* self, int rc);
    static void handle_disconnect(mosquitto*, void* self, int rc);
    static void handle_message(mosquitto*, void* self, const mosquitto_message* msg);
    static void handle_publish(mosquitto*, void* self, int mid);

    void try_connect();
    void attach_socket();
    void detach_socket();
    void update_events();
    void on_socket_ready(std::uint32_t revents);
    void on_misc_tick();
    void schedule_reconnect(const char* reason);

    EventLoop& loop_;
    Options    opts_;
    mosquitto* mosq_ = nullptr;     // Con trỏ handler

    int           fd_     = -1;
    std::uint32_t events_ = 0;

    bool started_   = false;
    bool stopping_  = false;
    bool connected_ = false;
    bool host_set_  = false;
    int  connack_   = 0;
    std::chrono::seconds backoff_;  // Thời gian chờ trước khi kết nối lại

    Timer misc_timer_;
    Timer reconnect_timer_;

    std::vector<std::pair<std::string, int>> subscriptions_;

    ConnectHandler    on_connect_;
    DisconnectHandler on_disconnect_;
    MessageHandler    on_message_;
    PublishHandler    on_publish_;
};

} // namespace sensornode
