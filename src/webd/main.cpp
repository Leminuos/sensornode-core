#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "webd/api.h"
#include "webd/daemon_link.h"
#include "webd/history.h"
#include "webd/http_server.h"
#include "webd/sysinfo.h"

#include "git_version.h"

#include <getopt.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace {

bool show_help    = false;
bool show_version = false;

struct Config {
    std::string bind             = "0.0.0.0";
    int         port             = 80;
    std::string www_dir          = "/usr/share/sensornode-web";
    std::string db_path          = "/data/telemetry/telemetry.db";
    std::string telemetry_socket = "/run/sensornode/telemetry.sock";
    std::string settings_socket  = "/run/sensornode/settings.sock";
    std::string ota_socket       = "/run/sensornode/ota.sock";
    std::string power_socket     = "/run/sensornode/power.sock";
    std::string build;
    std::string journalctl       = "journalctl";
    std::string upload_dir       = "/var/lib/sensornode-ota/upload";
    std::string wpa_ctrl_dir     = "/run/wpa_supplicant";
    std::string wpa_local_dir    = "/run/sensornode";
    sensornode::web::SysPaths paths;
};

// Đọc một số nguyên dương từ chuỗi.
bool parse_positive(const char* text, long& out) {
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0) return false;
    out = value;
    return true;
}

void print_usage()
{
    std::fprintf(stdout,
        "Usage: sensornode-webd [options]\n"
        "\n"
        "  -b, --bind ADDR              IPv4 address to listen on (default: 0.0.0.0)\n"
        "  -p, --port PORT              HTTP port (default: 80)\n"
        "  -w, --www DIR                static files of sensornode-web (default: /usr/share/sensornode-web)\n"
        "  -d, --db-path PATH           telemetry database, opened read-only (default: /data/telemetry/telemetry.db)\n"
        "      --telemetry-socket PATH  (default: /run/sensornode/telemetry.sock)\n"
        "      --settings-socket PATH   (default: /run/sensornode/settings.sock)\n"
        "      --ota-socket PATH        (default: /run/sensornode/ota.sock)\n"
        "      --power-socket PATH      (default: /run/sensornode/power.sock)\n"
        "      --eth IFACE              Ethernet interface (default: eth0)\n"
        "      --wifi IFACE             Wi-Fi interface (default: wlan0)\n"
        "      --data-dir DIR           partition shown as data storage (default: /data)\n"
        "      --fb DIR                 framebuffer of the screen (default: /sys/class/graphics/fb0)\n"
        "      --build dev|product      override the build read from /etc/os-release\n"
        "      --journalctl PATH        journalctl binary for the error log (default: journalctl)\n"
        "      --wpa-ctrl DIR           wpa_supplicant ctrl_interface directory (default: /run/wpa_supplicant)\n"
        "      --wpa-local DIR          where webd binds its reply socket, visible to wpa_supplicant\n"
        "                               (default: /run/sensornode)\n"
        "      --upload-dir DIR         where uploaded .swu files go, shared with otad\n"
        "                               (default: /var/lib/sensornode-ota/upload)\n"
        "  -h, --help                   show this help\n"
        "  -v, --version                show version\n"
    );
}

enum LongOnly {
    kTelemetrySocket = 256,
    kSettingsSocket,
    kOtaSocket,
    kPowerSocket,
    kEth,
    kWifi,
    kDataDir,
    kFb,
    kBuild,
    kJournalctl,
    kUploadDir,
    kWpaCtrl,
    kWpaLocal,
};

bool parse_args(int argc, char* argv[], Config& cfg)
{
    static const char short_opts[] = ":b:p:w:d:hv";

    static const option long_opts[] = {
        {"bind",             required_argument, nullptr, 'b'},
        {"port",             required_argument, nullptr, 'p'},
        {"www",              required_argument, nullptr, 'w'},
        {"db-path",          required_argument, nullptr, 'd'},
        {"telemetry-socket", required_argument, nullptr, kTelemetrySocket},
        {"settings-socket",  required_argument, nullptr, kSettingsSocket},
        {"ota-socket",       required_argument, nullptr, kOtaSocket},
        {"power-socket",     required_argument, nullptr, kPowerSocket},
        {"eth",              required_argument, nullptr, kEth},
        {"wifi",             required_argument, nullptr, kWifi},
        {"data-dir",         required_argument, nullptr, kDataDir},
        {"fb",               required_argument, nullptr, kFb},
        {"build",            required_argument, nullptr, kBuild},
        {"journalctl",       required_argument, nullptr, kJournalctl},
        {"upload-dir",       required_argument, nullptr, kUploadDir},
        {"wpa-ctrl",         required_argument, nullptr, kWpaCtrl},
        {"wpa-local",        required_argument, nullptr, kWpaLocal},
        {"help",             no_argument,       nullptr, 'h'},
        {"version",          no_argument,       nullptr, 'v'},
        {nullptr,            0,                 nullptr,  0 },
    };

    int opt;
    long v;
    while ((opt = getopt_long(argc, argv, short_opts, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 'b': cfg.bind = optarg; break;
        case 'p':
            if (!parse_positive(optarg, v) || v > 65535) {
                std::fprintf(stderr, "%s: invalid --port '%s'\n", argv[0], optarg);
                return false;
            }
            cfg.port = static_cast<int>(v);
            break;
        case 'w': cfg.www_dir = optarg; break;
        case 'd': cfg.db_path = optarg; break;
        case kTelemetrySocket: cfg.telemetry_socket = optarg; break;
        case kSettingsSocket:  cfg.settings_socket = optarg; break;
        case kOtaSocket:       cfg.ota_socket = optarg; break;
        case kPowerSocket:     cfg.power_socket = optarg; break;
        case kEth:             cfg.paths.eth_iface = optarg; break;
        case kWifi:            cfg.paths.wifi_iface = optarg; break;
        case kDataDir:         cfg.paths.data_dir = optarg; break;
        case kFb:              cfg.paths.fb_dir = optarg; break;
        case kBuild:
            cfg.build = optarg;
            if (cfg.build != "dev" && cfg.build != "product") {
                std::fprintf(stderr, "%s: --build must be dev or product\n", argv[0]);
                return false;
            }
            break;
        case kJournalctl: cfg.journalctl = optarg; break;
        case kUploadDir:  cfg.upload_dir = optarg; break;
        case kWpaCtrl:    cfg.wpa_ctrl_dir = optarg; break;
        case kWpaLocal:   cfg.wpa_local_dir = optarg; break;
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

    if (cfg.build.empty()) cfg.build = sensornode::web::read_build(cfg.paths);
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
            std::printf("sensornode-webd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
            return EXIT_SUCCESS;
        }

        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d", SENSORNODE_VERSION, SENSORNODE_GIT,
                      static_cast<int>(getpid()));
        SN_LOG_INFO("main", "config build=%s www=%s db=%s", cfg.build.c_str(), cfg.www_dir.c_str(),
                    cfg.db_path.c_str());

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

        sensornode::web::HttpServer::Options hopts;
        hopts.bind       = cfg.bind;
        hopts.port       = cfg.port;
        hopts.static_dir = cfg.www_dir;
        sensornode::web::HttpServer http(loop, hopts);
        SN_LOG_INFO("http", "listening addr=%s port=%d", cfg.bind.c_str(), cfg.port);

        sensornode::web::History history(cfg.db_path);
        sensornode::web::DaemonLink telemetry(loop, "telemetryd", cfg.telemetry_socket);
        sensornode::web::DaemonLink settings(loop, "settingsd", cfg.settings_socket);
        sensornode::web::DaemonLink ota(loop, "otad", cfg.ota_socket);
        sensornode::web::DaemonLink power(loop, "powerd", cfg.power_socket);

        sensornode::web::Api::Options aopts;
        aopts.paths      = cfg.paths;
        aopts.build      = cfg.build;
        aopts.journalctl = cfg.journalctl;
        aopts.upload_dir = cfg.upload_dir;
        // wpa_supplicant gửi phản hồi tới socket của webd, nên socket không được nằm trong PrivateTmp.
        sensornode::web::Wifi wifi(loop, cfg.wpa_ctrl_dir + "/" + cfg.paths.wifi_iface, cfg.wpa_local_dir);
        sensornode::web::Api api(loop, http, history, {telemetry, settings, ota, power, wifi}, aopts);
        api.start();

        sensornode::Watchdog watchdog(loop, [] { return true; });

        SN_LOG_NOTICE("main", "ready");
        sensornode::systemd::notify("READY=1");
        loop.run();

        loop.remove(signals.getfd());

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
