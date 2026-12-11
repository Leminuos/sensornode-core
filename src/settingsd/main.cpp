#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/ipc/unix_server.h"
#include "settingsd/protocol.h"
#include "settingsd/store.h"

#include "git_version.h"

#include <getopt.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>

namespace {

bool show_help    = false;
bool show_version = false;

struct Config {
    std::string socket_path = "/run/sensornode/settings.sock";
    std::string settings    = "/var/lib/sensornode-settings/settings.json";
};

void print_usage()
{
    std::fprintf(stdout,
        "Usage: sensornode-settingsd [options]\n"
        "\n"
        "  -s, --socket-path PATH  control socket (default: /run/sensornode/settings.sock)\n"
        "  -S, --settings PATH     settings file (default: /var/lib/sensornode-settings/settings.json)\n"
        "  -h, --help              show this help\n"
        "  -v, --version           show version\n"
    );
}

bool parse_args(int argc, char* argv[], Config& cfg)
{
    static const char short_opts[] = ":s:S:hv";

    static const option long_opts[] = {
        {"socket-path", required_argument, nullptr, 's'},
        {"settings",    required_argument, nullptr, 'S'},
        {"help",        no_argument,       nullptr, 'h'},
        {"version",     no_argument,       nullptr, 'v'},
        {nullptr,       0,                 nullptr,  0 },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, short_opts, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 's': cfg.socket_path = optarg; break;
        case 'S': cfg.settings = optarg; break;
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
            std::printf("sensornode-settingsd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
            return EXIT_SUCCESS;
        }

        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d", SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));

        auto& loop = sensornode::EventLoop::instance();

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

        sensornode::settings::Store store(cfg.settings);
        SN_LOG_INFO("settings", "path=%s", cfg.settings.c_str());

        sensornode::UnixServer::Options sopts;
        sopts.path = cfg.socket_path;
        sensornode::UnixServer server(sopts);
        SN_LOG_INFO("ipc", "listening path=%s", sopts.path.c_str());

        server.on_connect([&](sensornode::UnixServer::ClientId id, const sensornode::PeerCred& peer) {
            SN_LOG_INFO("ipc", "client connected cid=%" PRIu64 " pid=%d uid=%d gid=%d", id,
                        static_cast<int>(peer.pid), static_cast<int>(peer.uid), static_cast<int>(peer.gid));
            server.send(id, sensornode::settings::make_hello(store));
            return true;
        });

        server.on_disconnect([&](sensornode::UnixServer::ClientId id, const char* reason) {
            SN_LOG_INFO("ipc", "client disconnected: %s cid=%" PRIu64, reason, id);
        });

        std::string event;
        server.on_line([&](sensornode::UnixServer::ClientId id, const std::string& line) {
            server.send(id, sensornode::settings::handle_command(line, store, event));
            if (!event.empty()) server.broadcast(event);
        });

        sensornode::Watchdog watchdog([] { return true; });

        SN_LOG_NOTICE("main", "ready");
        sensornode::systemd::notify("READY=1");
        loop.run();

        store.flush();

        loop.remove(signals.getfd());

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
