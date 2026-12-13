#include "common/core/device_id.h"
#include "common/core/log.h"
#include "otad/application.h"

#include "git_version.h"

#include <getopt.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace {

using sensornode::ota::Config;

bool parse_port(const char* text, int& out) {
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0 || value > 65535) return false;
    out = static_cast<int>(value);
    return true;
}

void print_usage()
{
    std::fprintf(stdout,
        "Usage: sensornode-otad [options]\n"
        "\n"
        "  -f, --fake-installer        simulate download/install instead of running SWUpdate\n"
        "  -d, --pending-file PATH     version under trial, used to detect rollback, empty to disable\n"
        "                              (default: /var/lib/sensornode-ota/pending-version)\n"
        "  -m, --mqtt-host HOST        MQTT broker for update manifests (default: MQTT disabled)\n"
        "  -P, --mqtt-port PORT        MQTT broker port (default: 1883)\n"
        "  -T, --mqtt-topic TOPIC      manifest topic (default: ota/latest)\n"
        "  -n, --node-id ID            node id in the MQTT client id (default: network MAC)\n"
        "  -F, --force-update          offer every valid manifest, even if not newer than sw_version\n"
        "  -u, --upload-dir DIR        files accepted by install {file} (default: /var/lib/sensornode-ota/upload)\n"
        "  -h, --help                  show this help\n"
        "  -v, --version               show version\n"
    );
}

} // namespace

int main(int argc, char* argv[])
{
    Config cfg;

    static const char short_opts[] = ":fd:m:P:T:n:Fu:hv";

    static const option long_opts[] = {
        {"fake-installer",  no_argument,       nullptr, 'f'},
        {"pending-file",    required_argument, nullptr, 'd'},
        {"mqtt-host",       required_argument, nullptr, 'm'},
        {"mqtt-port",       required_argument, nullptr, 'P'},
        {"mqtt-topic",      required_argument, nullptr, 'T'},
        {"node-id",         required_argument, nullptr, 'n'},
        {"force-update",    no_argument,       nullptr, 'F'},
        {"upload-dir",      required_argument, nullptr, 'u'},
        {"help",            no_argument,       nullptr, 'h'},
        {"version",         no_argument,       nullptr, 'v'},
        {nullptr,           0,                 nullptr,  0 },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, short_opts, long_opts, nullptr)) != -1) {
        switch (opt) {
        case 'f': cfg.fake_installer = true; break;
        case 'd': cfg.pending_file = optarg; break;
        case 'm': cfg.mqtt_host = optarg; break;
        case 'P':
            if (!parse_port(optarg, cfg.mqtt_port)) {
                std::fprintf(stderr, "%s: invalid --mqtt-port '%s'\n", argv[0], optarg);
                return 2;
            }
            break;
        case 'T': cfg.mqtt_topic = optarg; break;
        case 'n': cfg.node_id = optarg; break;
        case 'F': cfg.force_update = true; break;
        case 'u': cfg.upload_dir = optarg; break;
        case 'h':
            print_usage();
            return EXIT_SUCCESS;
        case 'v':
            std::printf("sensornode-otad %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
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

    if (cfg.node_id.empty()) cfg.node_id = sensornode::default_device_id();
    if (cfg.node_id.empty() || cfg.node_id.find_first_of("/+#") != std::string::npos) {
        std::fprintf(stderr, "%s: invalid --node-id '%s'\n", argv[0], cfg.node_id.c_str());
        return 2;
    }

    if (optind < argc) {
        std::fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], argv[optind]);
        print_usage();
        return 2;
    }

    try {
        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d",
                      SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));

        sensornode::ota::Application app(cfg);
        app.run();

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
