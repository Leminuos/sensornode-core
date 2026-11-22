#include "common/core/device_id.h"
#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/core/timer.h"
#include "common/ipc/unix_client.h"
#include "common/mqtt/mqtt_client.h"
#include "otad/control_server.h"
#include "otad/install/installer.h"
#include "otad/manifest.h"
#include "otad/ota_manager.h"
#include "otad/rebooter.h"
#include "otad/system_info.h"

#include "git_version.h"

#include <getopt.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;

constexpr auto kCheckTimeout    = 5s;
constexpr auto kTrialPollPeriod = 10s;

bool show_help    = false;
bool show_version = false;

const char* or_unknown(const std::optional<std::string>& value) {
    return value ? value->c_str() : "?";
}

std::string or_unknown(const std::optional<int>& value) {
    return value ? std::to_string(*value) : "?";
}

bool parse_port(const char* text, int& out) {
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0 || value > 65535) return false;
    out = static_cast<int>(value);
    return true;
}

std::vector<std::string> split_words(const std::string& text) {
    std::istringstream in(text);
    std::vector<std::string> words;
    for (std::string word; in >> word;) words.push_back(word);
    return words;
}

struct Config {
    bool        fake_installer = false;
    bool        force_update   = false;
    std::string socket_path    = "/run/sensornode/ota.sock";
    std::string swupdate_tool  = "/usr/bin/09-swupdate-args";
    std::string progress_sock  = "/tmp/swupdateprog";
    std::string reboot_cmd     = "systemctl reboot";
    std::string pending_file   = "/var/lib/sensornode-ota/pending-version";
    std::string mqtt_host;
    int         mqtt_port      = 1883;
    std::string mqtt_topic     = "ota/latest";
    std::string node_id;
    std::string settings_socket = "/run/sensornode/settings.sock";
    std::string upload_dir      = "/var/lib/sensornode-ota/upload";
    sensornode::ota::SystemInfo::Paths sys;
};

void print_usage()
{
    std::fprintf(stdout,
        "Usage: sensornode-otad [options]\n"
        "\n"
        "  -f, --fake-installer        simulate download/install instead of running SWUpdate\n"
        "  -s, --socket-path PATH      control socket (default: /run/sensornode/ota.sock)\n"
        "  -t, --swupdate-tool PATH    update launcher, run as 'PATH <url>' (default: /usr/bin/09-swupdate-args)\n"
        "  -p, --progress-socket PATH  SWUpdate progress socket (default: /tmp/swupdateprog)\n"
        "  -r, --reboot-cmd CMD        reboot command, split on spaces (default: systemctl reboot)\n"
        "  -d, --pending-file PATH     version under trial, used to detect rollback, empty to disable\n"
        "                              (default: /var/lib/sensornode-ota/pending-version)\n"
        "  -w, --sw-versions PATH      firmware version file (default: /etc/sw-versions)\n"
        "  -e, --fw-env-config PATH    U-Boot env config (default: /etc/fw_env.config)\n"
        "  -k, --cmdline PATH          kernel command line (default: /proc/cmdline)\n"
        "  -m, --mqtt-host HOST        MQTT broker for update manifests (default: MQTT disabled)\n"
        "  -P, --mqtt-port PORT        MQTT broker port (default: 1883)\n"
        "  -T, --mqtt-topic TOPIC      manifest topic (default: ota/latest)\n"
        "  -n, --node-id ID            node id in the MQTT client id (default: network MAC)\n"
        "  -F, --force-update          offer every valid manifest, even if not newer than sw_version\n"
        "  -S, --settings-socket PATH  follow mqtt_host/mqtt_port in settingsd, empty to disable\n"
        "                              (default: /run/sensornode/settings.sock)\n"
        "  -u, --upload-dir DIR        files accepted by install {file} (default: /var/lib/sensornode-ota/upload)\n"
        "  -h, --help                  show this help\n"
        "  -v, --version               show version\n"
    );
}

bool parse_args(int argc, char* argv[], Config& cfg)
{
    static const char short_opts[] = ":fs:t:p:r:d:w:e:k:m:P:T:n:FS:u:hv";

    static const option long_opts[] = {
        {"fake-installer",  no_argument,       nullptr, 'f'},
        {"socket-path",     required_argument, nullptr, 's'},
        {"swupdate-tool",   required_argument, nullptr, 't'},
        {"progress-socket", required_argument, nullptr, 'p'},
        {"reboot-cmd",      required_argument, nullptr, 'r'},
        {"pending-file",    required_argument, nullptr, 'd'},
        {"sw-versions",     required_argument, nullptr, 'w'},
        {"fw-env-config",   required_argument, nullptr, 'e'},
        {"cmdline",         required_argument, nullptr, 'k'},
        {"mqtt-host",       required_argument, nullptr, 'm'},
        {"mqtt-port",       required_argument, nullptr, 'P'},
        {"mqtt-topic",      required_argument, nullptr, 'T'},
        {"node-id",         required_argument, nullptr, 'n'},
        {"force-update",    no_argument,       nullptr, 'F'},
        {"settings-socket", required_argument, nullptr, 'S'},
        {"upload-dir",      required_argument, nullptr, 'u'},
        {"help",            no_argument,       nullptr, 'h'},
        {"version",         no_argument,       nullptr, 'v'},
        {nullptr,           0,                 nullptr,  0 },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, short_opts, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 'f': cfg.fake_installer = true; break;
        case 's': cfg.socket_path = optarg; break;
        case 't': cfg.swupdate_tool = optarg; break;
        case 'p': cfg.progress_sock = optarg; break;
        case 'r': cfg.reboot_cmd = optarg; break;
        case 'd': cfg.pending_file = optarg; break;
        case 'w': cfg.sys.sw_versions = optarg; break;
        case 'e': cfg.sys.fw_env_config = optarg; break;
        case 'k': cfg.sys.cmdline = optarg; break;
        case 'm': cfg.mqtt_host = optarg; break;
        case 'P':
            if (!parse_port(optarg, cfg.mqtt_port)) {
                std::fprintf(stderr, "%s: invalid --mqtt-port '%s'\n", argv[0], optarg);
                return false;
            }
            break;
        case 'T': cfg.mqtt_topic = optarg; break;
        case 'n': cfg.node_id = optarg; break;
        case 'F': cfg.force_update = true; break;
        case 'S': cfg.settings_socket = optarg; break;
        case 'u': cfg.upload_dir = optarg; break;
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

    if (cfg.node_id.empty()) cfg.node_id = sensornode::default_device_id();
    if (cfg.node_id.empty() || cfg.node_id.find_first_of("/+#") != std::string::npos) {
        std::fprintf(stderr, "%s: invalid --node-id '%s'\n", argv[0], cfg.node_id.c_str());
        return false;
    }

    if (split_words(cfg.reboot_cmd).empty()) {
        std::fprintf(stderr, "%s: --reboot-cmd must not be empty\n", argv[0]);
        return false;
    }

    if (optind < argc) {
        std::fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], argv[optind]);
        print_usage();
        return false;
    }

    return true;
}

} // namespace

int main(int argc, char* argv[])
{
    try {
        sensornode::SignalFd signals{SIGTERM, SIGINT, SIGHUP};

        Config cfg;
        if (!parse_args(argc, argv, cfg)) return 2;

        if (show_help) {
            print_usage();
            return EXIT_SUCCESS;
        }

        if (show_version) {
            std::printf("sensornode-otad %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
            return EXIT_SUCCESS;
        }

        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d",
                      SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));

        const sensornode::ota::SystemInfo sys(cfg.sys);
        const auto st = sys.read();
        SN_LOG_INFO("sys", "firmware sw_version=%s running_slot=%s active_slot=%s ustate=%s boot_count=%s boot_limit=%s",
                    or_unknown(st.sw_version), or_unknown(st.running_slot), or_unknown(st.active_slot),
                    or_unknown(st.ustate).c_str(), or_unknown(st.boot_count).c_str(),
                    or_unknown(st.boot_limit).c_str());
        // Không đọc được vẫn chạy tiếp để UI còn hỏi được status và thấy lỗi.
        for (const auto& e : st.errors) {
            SN_LOG_WARN("sys", "read failed source=%s: %s", e.source, e.message.c_str());
        }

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

        std::unique_ptr<sensornode::ota::Installer> installer;
        if (cfg.fake_installer) {
            installer = sensornode::ota::make_fake_installer(loop);
            SN_LOG_INFO("ota", "installer=fake");
        } else {
            installer = sensornode::ota::make_swupdate_installer(loop, cfg.swupdate_tool, cfg.progress_sock);
            SN_LOG_INFO("ota", "installer=swupdate tool=%s progress=%s", cfg.swupdate_tool.c_str(), cfg.progress_sock.c_str());
        }

        auto rebooter = std::make_unique<sensornode::ota::Rebooter>(loop, split_words(cfg.reboot_cmd));
        sensornode::ota::OtaManager ota(std::move(installer), std::move(rebooter), sys, st, cfg.pending_file);
        ota.set_force_update(cfg.force_update);
        ota.set_upload_dir(cfg.upload_dir);
        if (cfg.force_update) SN_LOG_WARN("ota", "force-update enabled: manifests are not compared with sw_version");
        SN_LOG_INFO("ota", "initial state=%s", sensornode::ota::state_name(ota.snapshot().state));

        const auto update_status = [&]() {
            sensornode::systemd::notify(
                std::string("STATUS=state=") + sensornode::ota::state_name(ota.snapshot().state) +
                " sw_version=" + or_unknown(st.sw_version) + " slot=" + or_unknown(st.running_slot));
        };

        sensornode::ota::ControlServer control(loop, cfg.socket_path, sys, ota);

        ota.on_change([&](sensornode::ota::OtaChange change, const sensornode::ota::Snapshot& snapshot) {
            control.broadcast(change, snapshot);
            if (change == sensornode::ota::OtaChange::state) update_status();
        });

        // check: subscribe lại để broker gửi lại manifest retained, trả lời khi manifest tới
        // hoặc hết kCheckTimeout (broker không giữ manifest nào).
        std::unique_ptr<sensornode::MqttClient> mqtt;
        std::vector<sensornode::ota::ControlServer::CheckResultHandler> check_waiters;
        const auto finish_check = [&](sensornode::ota::OtaError err) {
            auto waiters = std::move(check_waiters);
            check_waiters.clear();
            for (auto& on_result : waiters) on_result(err);
        };
        sensornode::Timer check_timer(loop, [&](std::uint64_t) {
            SN_LOG_INFO("ota", "check finished: no manifest received");
            finish_check(sensornode::ota::OtaError::none);
        });
        control.on_check([&](sensornode::ota::ControlServer::CheckResultHandler on_result) {
            if (!mqtt || !mqtt->connected()) {
                on_result(sensornode::ota::OtaError::mqtt_unavailable);
                return;
            }
            check_waiters.push_back(std::move(on_result));
            if (check_waiters.size() > 1) return;
            SN_LOG_INFO("ota", "check requested topic=%s", cfg.mqtt_topic.c_str());
            if (!mqtt->resubscribe(cfg.mqtt_topic, 1)) {
                finish_check(sensornode::ota::OtaError::mqtt_unavailable);
                return;
            }
            check_timer.start_oneshot(kCheckTimeout);
        });

        // Broker lấy từ --mqtt-host, settingsd ghi đè khi người dùng đã đặt mqtt_host.
        const auto use_broker = [&](const std::string& host, int port) {
            if (host.empty()) return;
            if (mqtt) {
                if (host == mqtt->host() && port == mqtt->port()) return;
                SN_LOG_NOTICE("mqtt", "broker changed host=%s port=%d", host.c_str(), port);
                mqtt->set_broker(host, port);
                return;
            }

            sensornode::MqttClient::Options mopts;
            mopts.host      = host;
            mopts.port      = port;
            mopts.client_id = "otad-" + cfg.node_id;
            mqtt = std::make_unique<sensornode::MqttClient>(loop, mopts);

            mqtt->subscribe(cfg.mqtt_topic, 1);
            mqtt->on_connect([&]() {
                SN_LOG_INFO("mqtt", "connected host=%s port=%d", mqtt->host().c_str(), mqtt->port());
            });
            mqtt->on_disconnect([&](const char* reason, std::chrono::seconds retry_in) {
                SN_LOG_WARN("mqtt", "disconnected: %s retry_in=%llds", reason,
                            static_cast<long long>(retry_in.count()));
                if (!check_waiters.empty()) {
                    check_timer.stop();
                    finish_check(sensornode::ota::OtaError::mqtt_unavailable);
                }
            });
            mqtt->on_message([&](const std::string& topic, std::string_view payload, bool retained) {
                if (topic != cfg.mqtt_topic) return;
                SN_LOG_DEBUG("mqtt", "manifest received retained=%d payload=%s", retained, sensornode::log::quote(payload).c_str());
                // Payload rỗng là cách xoá retained message trên broker.
                if (payload.empty()) {
                    ota.offer(std::nullopt);
                } else {
                    sensornode::ota::Manifest m;
                    const auto err = sensornode::ota::parse_manifest(payload, m);
                    if (err == sensornode::ota::OtaError::none) {
                        ota.offer(std::move(m));
                    } else {
                        SN_LOG_WARN("mqtt", "manifest rejected: %s topic=%s", sensornode::ota::error_name(err),
                                    topic.c_str());
                    }
                }
                if (!check_waiters.empty()) {
                    check_timer.stop();
                    finish_check(sensornode::ota::OtaError::none);
                }
            });

            SN_LOG_INFO("mqtt", "broker host=%s port=%d client_id=%s topic=%s", host.c_str(),
                        port, mopts.client_id.c_str(), cfg.mqtt_topic.c_str());
            mqtt->start();
        };
        use_broker(cfg.mqtt_host, cfg.mqtt_port);
        if (!mqtt) SN_LOG_INFO("mqtt", "disabled reason=\"no --mqtt-host\"");

        std::unique_ptr<sensornode::UnixClient> settings;
        if (!cfg.settings_socket.empty()) {
            settings = std::make_unique<sensornode::UnixClient>(loop, cfg.settings_socket);
            settings->on_line([&](const std::string& line) {
                const auto msg = nlohmann::json::parse(line, nullptr, false);
                if (msg.is_discarded() || !msg.is_object()) return;
                const std::string type = msg.value("type", "");
                if (type != "hello" && type != "changed") return;
                const nlohmann::json values = msg.value("settings", nlohmann::json::object());
                if (!values.is_object()) return;
                const std::string host = values.value("mqtt_host", "");
                if (host.empty()) use_broker(cfg.mqtt_host, cfg.mqtt_port);
                else use_broker(host, values.value("mqtt_port", 1883));
            });
            settings->start();
        }

        // ota-confirm-boot commit bản chạy thử mà không báo otad, nên hỏi lại U-Boot env cho tới khi xong.
        sensornode::Timer trial_poll(loop, [&](std::uint64_t) {
            const auto now = sys.read();
            if (now.trial_boot()) return;
            SN_LOG_NOTICE("ota", "trial boot finished ustate=%s", or_unknown(now.ustate).c_str());
            trial_poll.stop();
            control.broadcast_system(now);
        });
        if (st.trial_boot()) trial_poll.start_periodic(kTrialPollPeriod);

        // Chưa có việc background nào để kiểm tra, tick chạy được nghĩa là loop không bị kẹt.
        sensornode::Watchdog watchdog(loop, [] { return true; });

        SN_LOG_NOTICE("main", "ready");
        sensornode::systemd::notify("READY=1");
        update_status();
        loop.run();

        if (mqtt) mqtt->stop();
        loop.remove(signals.getfd());

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
