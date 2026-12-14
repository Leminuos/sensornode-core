#include "common/core/log.h"
#include "webd/application.h"
#include "webd/sysinfo.h"

#include "git_version.h"

#include <getopt.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace {

using sensornode::web::Config;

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
        "  -d, --db-path PATH           telemetry database, opened read-only (default: /data/telemetry/telemetry.db)\n"
        "      --build dev|product      override the build read from /etc/os-release\n"
        "      --upload-dir DIR         where uploaded .swu files go, shared with otad\n"
        "                               (default: /var/lib/sensornode-ota/upload)\n"
        "  -h, --help                   show this help\n"
        "  -v, --version                show version\n"
    );
}

enum LongOnly {
    kBuild = 256,
    kUploadDir,
};

} // namespace

int main(int argc, char* argv[])
{
    Config cfg;

    static const char short_opts[] = ":b:p:d:hv";

    static const option long_opts[] = {
        {"bind",             required_argument, nullptr, 'b'},
        {"port",             required_argument, nullptr, 'p'},
        {"db-path",          required_argument, nullptr, 'd'},
        {"build",            required_argument, nullptr, kBuild},
        {"upload-dir",       required_argument, nullptr, kUploadDir},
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
                return 2;
            }
            cfg.port = static_cast<int>(v);
            break;
        case 'd': cfg.db_path = optarg; break;
        case kBuild:
            cfg.build = optarg;
            if (cfg.build != "dev" && cfg.build != "product") {
                std::fprintf(stderr, "%s: --build must be dev or product\n", argv[0]);
                return 2;
            }
            break;
        case kUploadDir:  cfg.upload_dir = optarg; break;
        case 'h':
            print_usage();
            return EXIT_SUCCESS;
        case 'v':
            std::printf("sensornode-webd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
            return EXIT_SUCCESS;
        case ':':
            std::fprintf(stderr, "%s: option '%s' requires an argument\n", argv[0], argv[optind - 1]);
            print_usage();
            return 2;
        case '?':
        default:
            std::fprintf(stderr, "%s: unknown option '%s'\n", argv[0], argv[optind - 1]);
            print_usage();
            return 2;
        }
    }

    if (optind < argc) {
        std::fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], argv[optind]);
        print_usage();
        return 2;
    }

    if (cfg.build.empty()) cfg.build = sensornode::web::SystemInfo::read_build();

    try {
        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d", SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));
        SN_LOG_INFO("main", "config build=%s db=%s", cfg.build.c_str(), cfg.db_path.c_str());

        sensornode::web::Application app(cfg);
        app.run();

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
