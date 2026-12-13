find_package(nlohmann_json 3.10 REQUIRED)

add_executable(sensornode-powerd
    application.cpp
    main.cpp
)

target_link_libraries(sensornode-powerd
    PRIVATE
        common_protocol
        nlohmann_json::nlohmann_json
)

target_include_directories(sensornode-powerd PRIVATE ${SENSORNODE_GENERATED_DIR})
add_dependencies(sensornode-powerd sensornode_git_version)

install(TARGETS sensornode-powerd RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
