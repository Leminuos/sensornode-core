#include "common/core/log.h"
#include "settingsd/application.h"

#include "git_version.h"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>

namespace {

void print_usage()
{
    std::fprintf(stdout,
        "Usage: sensornode-settingsd [options]\n"
        "\n"
        "  -S, --settings PATH     settings file (default: /var/lib/sensornode-settings/settings.json)\n"
        "  -h, --help              show this help\n"
        "  -v, --version           show version\n"
    );
}

} // namespace

int main(int argc, char* argv[])
{
    std::string settings_path;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage();
            return EXIT_SUCCESS;
        }
        if (arg == "-v" || arg == "--version") {
            std::printf("sensornode-settingsd %s (%s)\n", SENSORNODE_VERSION, SENSORNODE_GIT);
            return EXIT_SUCCESS;
        }
        if ((arg == "-S" || arg == "--settings") && i + 1 < argc) {
            settings_path = argv[++i];
            continue;
        }
        std::fprintf(stderr, "%s: invalid argument '%s'\n", argv[0], argv[i]);
        print_usage();
        return 2;
    }

    try {
        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d", SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));

        using sensornode::settings::Application;
        const auto app = settings_path.empty() ? std::make_unique<Application>() : std::make_unique<Application>(settings_path);
        app->run();

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
