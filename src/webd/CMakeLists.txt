find_package(PkgConfig REQUIRED)
pkg_check_modules(MICROHTTPD IMPORTED_TARGET libmicrohttpd)
if(NOT MICROHTTPD_FOUND)
    message(WARNING "libmicrohttpd not found, sensornode-webd is not built")
    return()
endif()

find_package(SQLite3 REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)

add_executable(sensornode-webd
    application.cpp
    main.cpp
    api/data_api.cpp
    api/http_errors.cpp
    api/journal.cpp
    api/ota_api.cpp
    api/settings_api.cpp
    api/swu_upload.cpp
    api/system_api.cpp
    api/wifi_api.cpp
    history.cpp
    http_server.cpp
    ipc/daemon_client.cpp
    model/network_model.cpp
    model/ota_model.cpp
    model/power_model.cpp
    model/settings_model.cpp
    model/telemetry_model.cpp
    sysinfo.cpp
    wifi.cpp
)

target_link_libraries(sensornode-webd
    PRIVATE
        common_protocol
        common_wpa
        nlohmann_json::nlohmann_json
        PkgConfig::MICROHTTPD
        SQLite::SQLite3
)

target_include_directories(sensornode-webd PRIVATE ${SENSORNODE_GENERATED_DIR})
add_dependencies(sensornode-webd sensornode_git_version)

install(TARGETS sensornode-webd RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
