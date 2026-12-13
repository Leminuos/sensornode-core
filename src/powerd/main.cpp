#include "common/core/log.h"
#include "powerd/application.h"

#include "git_version.h"

#include <unistd.h>

#include <cstdlib>
#include <exception>

int main()
{
    try {
        sensornode::log::init();

        SN_LOG_NOTICE("main", "starting version=%s git=%s pid=%d", SENSORNODE_VERSION, SENSORNODE_GIT, static_cast<int>(getpid()));

        sensornode::power::Application app;
        app.run();

        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        SN_LOG_ERR("main", "fatal: %s", e.what());
        return 1;
    }
}
