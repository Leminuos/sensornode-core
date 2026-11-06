#include "common/device_id.h"
#include "common/event_loop.h"
#include "common/log.h"
#include "common/signal_fd.h"
#include "common/systemd.h"
#include "common/timer.h"
#include "common/unix_client.h"
#include "common/unix_server.h"
#include "common/mqtt_client.h"
#include "telemetryd/forwarder.h"
#include "telemetryd/protocol.h"
#include "telemetryd/sensors.h"
#include "telemetryd/storage.h"

#include "git_version.h"

#include <getopt.h>
#include <nlohmann/json.hpp>
#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace {

bool show_help  = false;
bool show_version  = false;

struct Config {
    bool        fake_sensors = false;
    std::string i2c_bus      = "/dev/i2c-2";
    std::string socket_path  = "/run/sensornode/telemetry.sock";
    std::string db_path      = "/var/lib/sensornode/telemetry.db";
    std::string mqtt_host;
    int         mqtt_port    = 1883;
    std::string node_id;
    std::string settings_socket = "/run/sensornode/settings.sock";
    std::chrono::milliseconds interval{5000};
};

// Lấy sampling_period_s từ hello của settingsd.
std::optional<std::chrono::milliseconds> parse_sampling_period(const std::string& line) {
    const auto msg = nlohmann::json::parse(line, nullptr, false);
    if (msg.is_discarded() || !msg.is_object() || msg.value("type", "") != "hello") return std::nullopt;

    const auto settings = msg.find("settings");
    if (settings == msg.end() || !settings->is_object()) return std::nullopt;

    const auto value = settings->find("sampling_period_s");
    if (value == settings->end() || !value->is_number_integer()) return std::nullopt;

    const std::chrono::milliseconds ms{value->get<long long>() * 1000};
    if (ms < sensornode::kMinInterval || ms > sensornode::kMaxInterval) return std::nullopt;
    return ms;
}

// Đọc một số nguyên dương từ chuỗi.
bool parse_positive(const char* s, long& out) {
    errno = 0;
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);

    // strtol không báo lỗi bằng giá trị trả về
    // nên phải kiểm tra: errno (tràn số), end (rác phía sau, chuỗi rỗng), khoảng.
    if (errno != 0 || end == s || *end != '\0' || v <= 0) return false;
    out = v;
    return true;
}

void print_usage(void) {
    std::fprintf(stdout,
        "Usage: sensornode-telemetryd [options]\n"
        "\n"
        "  -f, --fake-sensors        use simulated sensors instead of I2C\n"
        "  -b, --i2c-bus PATH        I2C bus of the sensors (default: /dev/i2c-2)\n"
        "  -s, --socket-path PATH    control socket (default: /run/sensornode/telemetry.sock)\n"
        "  -d, --db-path PATH        SQLite database (default: /var/lib/sensornode/telemetry.db)\n"
        "  -i, --interval-ms MS      measurement period in ms (default: 5000)\n"
        "  -m, --mqtt-host HOST      MQTT broker, IP preferred (default: MQTT disabled)\n"
        "  -p, --mqtt-port PORT      MQTT broker port (default: 1883)\n"
        "  -n, --node-id ID          node id in MQTT topics (default: network MAC)\n"
        "  -S, --settings-socket PATH  read sampling_period_s from settingsd, empty to disable\n"
        "                            (default: /run/sensornode/settings.sock)\n"
        "  -h, --help                show this help\n"
        "  -v, --version             show version\n"
    );
}

bool parse_args(int argc, char* argv[], Config& cfg)
{
    static const char short_opts[] = ":fb:s:d:i:m:p:n:S:hv";

    static const option long_opts[] = {
        {"fake-sensors", no_argument,       nullptr, 'f'},
        {"i2c-bus",      required_argument, nullptr, 'b'},
        {"socket-path",  required_argument, nullptr, 's'},
        {"db-path",      required_argument, nullptr, 'd'},
        {"interval-ms",  required_argument, nullptr, 'i'},
        {"mqtt-host",    required_argument, nullptr, 'm'},
        {"mqtt-port",    required_argument, nullptr, 'p'},
        {"node-id",      required_argument, nullptr, 'n'},
        {"settings-socket", required_argument, nullptr, 'S'},
        {"help",         no_argument,       nullptr, 'h'},
        {"version",      no_argument,       nullptr, 'v'},
        {nullptr,        0,                 nullptr,  0 },
    };

    int opt;
    long v;
    while ((opt = getopt_long(argc, argv, short_opts, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 'f': cfg.fake_sensors = true; break;
        case 'b': cfg.i2c_bus = optarg; break;
        case 's': cfg.socket_path = optarg; break;
        case 'd': cfg.db_path = optarg; break;
        case 'i':
            if (!parse_positive(optarg, v)) {
                std::fprintf(stderr, "%s: invalid --interval-ms '%s'\n", argv[0], optarg);
                return false;
            }
            cfg.interval = std::chrono::milliseconds{v};
            break;
        case 'm': cfg.mqtt_host = optarg; break;
        case 'p':
            if (!parse_positive(optarg, v) || v > 65535) {
                std::fprintf(stderr, "%s: invalid --mqtt-port '%s'\n", argv[0], optarg);
                return false;
            }
            cfg.mqtt_port = static_cast<int>(v);
            break;
        case 'n': cfg.node_id = optarg; break;
        case 'S': cfg.settings_socket = optarg; break;
        case 'h': show_help = true; break;
        case 'v': show_version = true; break;
        case ':':
            std::fprintf(stderr, "%s: option '%s' requires an argument\n", argv[0], argv[optind - 1]);
            print_usage();
            return false;
        case '?':
        default:
            std::fprintf(stderr, "%s: unknown option '%s'\n", argv[0], argv[optind - 1]);
            print_usage();
            return false;
        }
    }

    if (optind < argc) {
        std::fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], argv[optind]);
        print_usage();
        return false;
    }

    // Interval ngắn hơn thời gian đo thì tick nào cũng bị bỏ qua.
    if (cfg.interval <= sensornode::kMeasureTime) {
        std::fprintf(stderr, "%s: --interval-ms must be greater than %lld\n",
                     argv[0], static_cast<long long>(sensornode::kMeasureTime.count()));
        return false;
    }

    if (cfg.node_id.empty()) cfg.node_id = sensornode::default_device_id();
    // Ký tự wildcard/phân cấp của MQTT không được nằm trong một level của topic.
    if (cfg.node_id.empty() || cfg.node_id.find_first_of("/+#") != std::string::npos) {
        std::fprintf(stderr, "%s: invalid --node-id '%s'\n", argv[0], cfg.node_id.c_str());
        return false;
    }

    return true;
}

} // namespace

int main(int argc, char *argv[]) {
    try {
        sensornode::SignalFd signals{SIGTERM, SIGINT, SIGHUP};

        Config cfg;
        if (!parse_args(argc, argv, cfg)) return 2;

        if (show_help) {
            print_usage();
            return EXIT_SUCCESS;
        }

        if (show_version) {
            std::printf("sensornode-telemetryd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
            return EXIT_SUCCESS;
        }

        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d",
                      SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));
        SN_LOG_INFO("main", "config node=%s interval=%lldms log_level=%s",
                    cfg.node_id.c_str(), static_cast<long long>(cfg.interval.count()),
                    sensornode::log::level_name(sensornode::log::level()));

        sensornode::EventLoop loop;

        loop.add(signals.getfd(), EPOLLIN, [&](std::uint32_t) {
            signals.drain([&](int signo) {
                switch (signo) {
                case SIGTERM:
                case SIGINT:
                    SN_LOG_NOTICE("main", "shutting down signal=SIG%s", sigabbrev_np(signo));
                    sensornode::systemd::notify("STOPPING=1");
                    loop.stop();
                    break;
                case SIGHUP:
                    SN_LOG_NOTICE("main", "reload not supported, ignored signal=SIGHUP");
                    break;
                default:
                    SN_LOG_WARN("main", "unexpected signal signo=%d", signo);
                    break;
                }
            });
        });

        std::unique_ptr<sensornode::Sensors> sensors;
        if (cfg.fake_sensors) {
            sensors = sensornode::make_fake_sensors();
        } else {
            sensors = sensornode::make_i2c_sensors(cfg.i2c_bus);
        }

        sensornode::Storage storage(cfg.db_path);
        SN_LOG_INFO("db", "opened path=%s", cfg.db_path.c_str());

        bool have_latest = false;
        sensornode::Sample latest;

        const std::string mac = sensornode::primary_mac();

        const char* mqtt_state = cfg.mqtt_host.empty() ? "disabled" : "connecting";
        std::function<void(std::chrono::milliseconds)> apply_interval;

        sensornode::UnixServer::Options sopts;
        sopts.path = cfg.socket_path;
        sensornode::UnixServer server(loop, sopts);
        SN_LOG_INFO("ipc", "listening path=%s", sopts.path.c_str());

        server.on_connect([&](sensornode::UnixServer::ClientId id, const sensornode::PeerCred& p) {
            SN_LOG_INFO("ipc", "client connected cid=%" PRIu64 " pid=%d uid=%d gid=%d", id,
                        static_cast<int>(p.pid), static_cast<int>(p.uid), static_cast<int>(p.gid));
            server.send(id, sensornode::make_hello(cfg.interval, cfg.node_id, mac, mqtt_state));
            return true;
        });

        server.on_disconnect([&](sensornode::UnixServer::ClientId id, const char* reason) {
            SN_LOG_INFO("ipc", "client disconnected: %s cid=%" PRIu64, reason, id);
        });

        server.on_line([&](sensornode::UnixServer::ClientId id, const std::string& line) {
            SN_LOG_DEBUG("ipc", "line received cid=%" PRIu64 " line=%s", id,
                         sensornode::log::quote(line).c_str());
            server.send(id, sensornode::handle_command(line, have_latest ? &latest : nullptr, apply_interval));
        });

        // ota-confirm-boot đọc sensors= và db= để quyết định commit slot.
        const char* sensors_state = "unknown";
        const char* db_state      = "unknown";
        const auto update_status = [&]() {
            const std::string st = "STATUS=interval=" + std::to_string(cfg.interval.count()) +
                                   "ms mqtt=" + mqtt_state + " sensors=" + sensors_state +
                                   " db=" + db_state;
            sensornode::systemd::notify(st);
        };

        std::unique_ptr<sensornode::MqttClient> mqtt;
        std::unique_ptr<sensornode::Forwarder>  forwarder;
        const std::string topic_base      = "sensornode/" + cfg.node_id;
        const std::string status_topic    = topic_base + "/status";
        const std::string telemetry_topic = topic_base + "/telemetry";

        if (!cfg.mqtt_host.empty()) {
            sensornode::MqttClient::Options mopts;
            mopts.host         = cfg.mqtt_host;
            mopts.port         = cfg.mqtt_port;
            mopts.client_id    = "telemetryd-" + cfg.node_id;
            mopts.will_topic   = status_topic;
            mopts.will_payload = "offline";
            mqtt = std::make_unique<sensornode::MqttClient>(loop, mopts);
            forwarder = std::make_unique<sensornode::Forwarder>(loop, storage, *mqtt, telemetry_topic);

            mqtt->on_connect([&]() {
                SN_LOG_INFO("mqtt", "connected host=%s port=%d", cfg.mqtt_host.c_str(), cfg.mqtt_port);
                mqtt->publish(status_topic, "online", 1, true);
                forwarder->on_connect();
                mqtt_state = "connected";
                update_status();
                server.broadcast(sensornode::make_mqtt_event(mqtt_state));
            });
            mqtt->on_disconnect([&](const char* reason, std::chrono::seconds retry_in) {
                SN_LOG_WARN("mqtt", "disconnected: %s retry_in=%llds", reason,
                            static_cast<long long>(retry_in.count()));
                mqtt_state = "disconnected";
                update_status();
                server.broadcast(sensornode::make_mqtt_event(mqtt_state));
            });

            SN_LOG_INFO("mqtt", "broker host=%s port=%d client_id=%s topic=%s/#",
                        cfg.mqtt_host.c_str(), cfg.mqtt_port, mopts.client_id.c_str(), topic_base.c_str());
            mqtt->start();
        } else {
            SN_LOG_INFO("mqtt", "disabled reason=\"no --mqtt-host\"");
        }

        bool measuring = false;
        auto last_sample_at = sensornode::monotonic_now();

        sensornode::Timer measure_done(loop, [&](std::uint64_t) {
            measuring = false;
            last_sample_at = sensornode::monotonic_now();
            sensornode::Sample s;
            s.ts_ms = sensornode::wall_now_ms();
            sensors->fetch(s);
            SN_LOG_DEBUG("sensor", "sample ts_ms=%" PRId64 " temp_c=%.2f humi_rh=%.2f lux=%.2f",
                         s.ts_ms, s.temp_c, s.humi_rh, s.lux);

            const bool stored = storage.insert(s);
            if (!stored) {
                SN_LOG_ERR("db", "insert failed: %s ts_ms=%" PRId64, storage.errmsg(), s.ts_ms);
            }

            const char* new_sensors = s.errors.empty() ? "ok" : "error";
            const char* new_db      = stored ? "ok" : "error";
            if (std::strcmp(new_sensors, sensors_state) != 0 || std::strcmp(new_db, db_state) != 0) {
                sensors_state = new_sensors;
                db_state      = new_db;
                update_status();
            }

            server.broadcast(sensornode::make_sample_event(s));
            if (forwarder && stored) {
                forwarder->on_sample(s.ts_ms);
            } else if (mqtt) {
                mqtt->publish(telemetry_topic, sensornode::make_sample_payload(s), 1, false);
            }
            latest = std::move(s);
            have_latest = true;
        });

        const auto start_measurement = [&]() {
            if (measuring) {
                SN_LOG_WARN("sensor", "tick skipped: previous measurement still running");
                return;
            }
            sensors->start();
            measuring = true;
            measure_done.start_oneshot(sensornode::kMeasureTime);
        };

        sensornode::Timer tick(loop, [&](std::uint64_t expirations) {
            if (expirations > 1) {
                SN_LOG_WARN("main", "ticks missed count=%" PRIu64 " interval=%lldms",
                            expirations - 1, static_cast<long long>(cfg.interval.count()));
            }
            start_measurement();
        });

        const auto run_maintenance = [&]() {
            const auto t0 = sensornode::monotonic_now();
            sensornode::MaintenanceStats st;
            if (!storage.maintenance(sensornode::wall_now_ms(), st)) {
                SN_LOG_ERR("db", "maintenance failed: %s", storage.errmsg());
                return;
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                sensornode::monotonic_now() - t0).count();
            SN_LOG_INFO("db", "maintenance done hours_aggregated=%d raw_purged=%d hourly_purged=%d took=%lldms",
                        st.hours_aggregated, st.raw_purged, st.hourly_purged, static_cast<long long>(ms));
        };

        sensornode::Timer maintenance(loop, [&](std::uint64_t) { run_maintenance(); });

        // Chạy ngay khi khởi động, không đợi hết chu kỳ đầu.
        start_measurement();
        tick.start_periodic(cfg.interval);
        run_maintenance();
        maintenance.start_periodic(sensornode::kMaintenanceInterval);

        auto max_sample_gap = 3 * cfg.interval + sensornode::kMeasureTime;
        sensornode::Watchdog watchdog(loop, [&]() {
            return sensornode::monotonic_now() - last_sample_at < max_sample_gap;
        });

        apply_interval = [&](std::chrono::milliseconds interval) {
            if (interval == cfg.interval) return;
            SN_LOG_NOTICE("main", "interval changed from=%lldms to=%lldms",
                          static_cast<long long>(cfg.interval.count()), static_cast<long long>(interval.count()));
            cfg.interval = interval;
            max_sample_gap = 3 * cfg.interval + sensornode::kMeasureTime;
            tick.start_periodic(cfg.interval);
            update_status();
            server.broadcast(sensornode::make_interval_event(cfg.interval));
        };

        // Chu kỳ người dùng chọn nằm ở settingsd, chỉ cần đọc một lần lúc khởi động.
        std::unique_ptr<sensornode::UnixClient> settings;
        if (!cfg.settings_socket.empty()) {
            settings = std::make_unique<sensornode::UnixClient>(loop, cfg.settings_socket);
            settings->on_line([&](const std::string& line) {
                const auto interval = parse_sampling_period(line);
                if (!interval) return;
                settings->stop();
                apply_interval(*interval);
            });
            settings->start();
        }

        // Báo READY sau khi socket đã listen để client order After= connect được ngay.
        SN_LOG_NOTICE("main", "ready");
        sensornode::systemd::notify("READY=1");
        update_status();
        loop.run();

        if (mqtt) mqtt->stop();
        if (forwarder) forwarder->save();

        loop.remove(signals.getfd());
        
        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
