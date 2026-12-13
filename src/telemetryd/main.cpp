#include "common/core/device_id.h"
#include "common/core/log.h"
#include "telemetryd/application.h"

#include "git_version.h"

#include <getopt.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace {

using sensornode::telemetry::Config;

// Đọc một số nguyên dương từ chuỗi.
bool parse_positive(const char* text, long& out) {
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);

    // strtol không báo lỗi bằng giá trị trả về
    // nên phải kiểm tra: errno (tràn số), end (rác phía sau, chuỗi rỗng), khoảng.
    if (errno != 0 || end == text || *end != '\0' || value <= 0) return false;
    out = value;
    return true;
}

void print_usage(void) {
    std::fprintf(stdout,
        "Usage: sensornode-telemetryd [options]\n"
        "\n"
        "  -f, --fake-sensors        use simulated sensors instead of I2C\n"
        "  -b, --i2c-bus PATH        I2C bus of the sensors (default: /dev/i2c-2)\n"
        "  -d, --db-path PATH        SQLite database (default: /var/lib/sensornode/telemetry.db)\n"
        "  -i, --interval-ms MS      measurement period in ms (default: 5000)\n"
        "  -m, --mqtt-host HOST      MQTT broker, IP preferred (default: MQTT disabled)\n"
        "  -p, --mqtt-port PORT      MQTT broker port (default: 1883)\n"
        "  -n, --node-id ID          node id in MQTT topics (default: network MAC)\n"
        "  -h, --help                show this help\n"
        "  -v, --version             show version\n"
    );
}

} // namespace

int main(int argc, char *argv[]) {
    Config cfg;

    static const char short_opts[] = ":fb:d:i:m:p:n:hv";

    static const option long_opts[] = {
        {"fake-sensors", no_argument,       nullptr, 'f'},
        {"i2c-bus",      required_argument, nullptr, 'b'},
        {"db-path",      required_argument, nullptr, 'd'},
        {"interval-ms",  required_argument, nullptr, 'i'},
        {"mqtt-host",    required_argument, nullptr, 'm'},
        {"mqtt-port",    required_argument, nullptr, 'p'},
        {"node-id",      required_argument, nullptr, 'n'},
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
        case 'd': cfg.db_path = optarg; break;
        case 'i':
            if (!parse_positive(optarg, v)) {
                std::fprintf(stderr, "%s: invalid --interval-ms '%s'\n", argv[0], optarg);
                return 2;
            }
            cfg.interval = std::chrono::milliseconds{v};
            break;
        case 'm': cfg.mqtt_host = optarg; break;
        case 'p':
            if (!parse_positive(optarg, v) || v > 65535) {
                std::fprintf(stderr, "%s: invalid --mqtt-port '%s'\n", argv[0], optarg);
                return 2;
            }
            cfg.mqtt_port = static_cast<int>(v);
            break;
        case 'n': cfg.node_id = optarg; break;
        case 'h':
            print_usage();
            return EXIT_SUCCESS;
        case 'v':
            std::printf("sensornode-telemetryd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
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

    // Interval ngắn hơn thời gian đo thì tick nào cũng bị bỏ qua.
    if (cfg.interval <= sensornode::kMeasureTime) {
        std::fprintf(stderr, "%s: --interval-ms must be greater than %lld\n",
                     argv[0], static_cast<long long>(sensornode::kMeasureTime.count()));
        return 2;
    }

    if (cfg.node_id.empty()) cfg.node_id = sensornode::default_device_id();

    // Ký tự wildcard/phân cấp của MQTT không được nằm trong một level của topic.
    if (cfg.node_id.empty() || cfg.node_id.find_first_of("/+#") != std::string::npos) {
        std::fprintf(stderr, "%s: invalid --node-id '%s'\n", argv[0], cfg.node_id.c_str());
        return 2;
    }

    try {
        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d", SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));
        SN_LOG_INFO("main", "config node=%s interval=%lldms log_level=%s",
                    cfg.node_id.c_str(), static_cast<long long>(cfg.interval.count()),
                    sensornode::log::level_name(sensornode::log::level()));

        sensornode::telemetry::Application app(cfg);
        app.run();

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
