find_package(PkgConfig REQUIRED)
pkg_check_modules(MOSQUITTO REQUIRED IMPORTED_TARGET libmosquitto)

add_library(common_core STATIC
    core/atomic_file.cpp
    core/device_id.cpp
    core/event_loop.cpp
    core/log.cpp
    core/process.cpp
    core/signal_fd.cpp
    core/systemd.cpp
    core/timer.cpp
)
target_include_directories(common_core PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(common_core PUBLIC sensornode_build_flags)
target_compile_definitions(common_core PUBLIC
    SENSORNODE_VERSION="${PROJECT_VERSION}"
)

add_library(common_ipc STATIC
    ipc/unix_client.cpp
    ipc/unix_server.cpp
)
target_link_libraries(common_ipc PUBLIC common_core)

find_package(nlohmann_json 3.10 REQUIRED)

add_library(common_protocol STATIC
    protocol/rpc.cpp
)
target_link_libraries(common_protocol PUBLIC common_ipc nlohmann_json::nlohmann_json)

add_library(common_mqtt STATIC
    mqtt/mqtt_client.cpp
)
target_link_libraries(common_mqtt
    PUBLIC  common_core
    PRIVATE PkgConfig::MOSQUITTO
)

add_library(common_wpa STATIC
    wpa/wpa_client.cpp
)
target_link_libraries(common_wpa PUBLIC common_core)
