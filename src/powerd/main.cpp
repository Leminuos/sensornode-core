#include "common/core/event_loop.h"
#include "common/core/log.h"
#include "common/core/process.h"
#include "common/core/signal_fd.h"
#include "common/core/systemd.h"
#include "common/ipc/unix_server.h"
#include "powerd/protocol.h"

#include "git_version.h"

#include <getopt.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace {

using sensornode::power::PowerError;

bool show_help    = false;
bool show_version = false;

std::vector<std::string> split_words(const std::string& text) {
    std::istringstream in(text);
    std::vector<std::string> words;
    for (std::string word; in >> word;) words.push_back(word);
    return words;
}

struct Config {
    std::string socket_path = "/run/sensornode/power.sock";
    std::string reboot_cmd  = "systemctl reboot";
};

void print_usage()
{
    std::fprintf(stdout,
        "Usage: sensornode-powerd [options]\n"
        "\n"
        "  -s, --socket-path PATH  control socket (default: /run/sensornode/power.sock)\n"
        "  -r, --reboot-cmd CMD    reboot command, split on spaces (default: systemctl reboot)\n"
        "  -h, --help              show this help\n"
        "  -v, --version           show version\n"
    );
}

bool parse_args(int argc, char* argv[], Config& cfg)
{
    static const char short_opts[] = ":s:r:hv";

    static const option long_opts[] = {
        {"socket-path", required_argument, nullptr, 's'},
        {"reboot-cmd",  required_argument, nullptr, 'r'},
        {"help",        no_argument,       nullptr, 'h'},
        {"version",     no_argument,       nullptr, 'v'},
        {nullptr,       0,                 nullptr,  0 },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, short_opts, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 's': cfg.socket_path = optarg; break;
        case 'r': cfg.reboot_cmd = optarg; break;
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

    if (split_words(cfg.reboot_cmd).empty()) {
        std::fprintf(stderr, "%s: --reboot-cmd must not be empty\n", argv[0]);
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
            std::printf("sensornode-powerd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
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

        sensornode::UnixServer::Options sopts;
        sopts.path = cfg.socket_path;
        sensornode::UnixServer server(sopts);
        SN_LOG_INFO("ipc", "listening path=%s", sopts.path.c_str());

        const std::vector<std::string> reboot_argv = split_words(cfg.reboot_cmd);
        sensornode::Process reboot;
        sensornode::UnixServer::ClientId waiting = 0;
        nlohmann::json pending;

        reboot.on_output([](const std::string& line) {
            SN_LOG_INFO("reboot", "%s", line.c_str());
        });
        reboot.on_exit([&](const sensornode::Process::ExitStatus& status) {
            if (status.success()) {
                SN_LOG_NOTICE("reboot", "command finished: %s", status.describe().c_str());
            } else {
                SN_LOG_ERR("reboot", "command failed: %s", status.describe().c_str());
            }
            const PowerError err = status.success() ? PowerError::none : PowerError::reboot_failed;
            server.send(waiting, sensornode::power::make_reboot_reply(pending, err));
        });

        server.on_connect([&](sensornode::UnixServer::ClientId id, const sensornode::PeerCred& peer) {
            SN_LOG_INFO("ipc", "client connected cid=%" PRIu64 " pid=%d uid=%d gid=%d", id,
                        static_cast<int>(peer.pid), static_cast<int>(peer.uid), static_cast<int>(peer.gid));
            server.send(id, sensornode::power::make_hello());
            return true;
        });

        server.on_disconnect([&](sensornode::UnixServer::ClientId id, const char* reason) {
            SN_LOG_INFO("ipc", "client disconnected: %s cid=%" PRIu64, reason, id);
        });

        server.on_line([&](sensornode::UnixServer::ClientId id, const std::string& line) {
            nlohmann::json base;
            if (const auto reply = sensornode::power::handle_command(line, base)) {
                server.send(id, *reply);
                return;
            }
            if (reboot.running()) {
                server.send(id, sensornode::power::make_reboot_reply(std::move(base), PowerError::already_rebooting));
                return;
            }
            try {
                reboot.start(reboot_argv);
            } catch (const std::exception& e) {
                SN_LOG_ERR("reboot", "spawn failed: %s", e.what());
                server.send(id, sensornode::power::make_reboot_reply(std::move(base), PowerError::reboot_failed));
                return;
            }
            const sensornode::PeerCred* p = server.peer(id);
            SN_LOG_NOTICE("reboot", "requested cid=%" PRIu64 " pid=%d cmd=%s", id,
                          p ? static_cast<int>(p->pid) : -1, reboot_argv[0].c_str());
            waiting = id;
            pending = std::move(base);
        });

        sensornode::Watchdog watchdog([] { return true; });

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
