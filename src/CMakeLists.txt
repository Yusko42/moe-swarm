option(SWARM_REQUIRE_UI "Require built web chat assets" OFF)

find_package(CLI11 REQUIRED)

set(SWARM_UI_DIST_DIR "${CMAKE_SOURCE_DIR}/web/dist")

add_subdirectory(types)
add_subdirectory(log)
add_subdirectory(auth)
add_subdirectory(net)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_subdirectory(process)
    add_subdirectory(measure)
endif()

add_subdirectory(initiator)
add_subdirectory(neighbor)

add_executable(swarm main.cpp)
target_compile_definitions(swarm PRIVATE SWARM_VERSION="v${PROJECT_VERSION}")
target_link_libraries(swarm PRIVATE CLI11::CLI11 initiator)
target_link_libraries(swarm PRIVATE CLI11::CLI11 neighbor)
target_link_libraries(swarm PRIVATE model_profile)

# Vite may run after configuration or between two builds of the same executable.
add_custom_target(swarm-ui
    COMMAND "${CMAKE_COMMAND}"
            "-DUI_DIST=${SWARM_UI_DIST_DIR}"
            "-DUI_DEST=$<TARGET_FILE_DIR:swarm>/ui"
            "-DREQUIRE_UI=${SWARM_REQUIRE_UI}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/copy_ui.cmake"
    VERBATIM
)
add_dependencies(swarm swarm-ui)

install(TARGETS swarm RUNTIME DESTINATION bin)

if(TARGET swarm-agent-rpc-launcher)
    install(TARGETS swarm-agent-rpc-launcher RUNTIME DESTINATION bin)
endif()

install(CODE "
    set(UI_DIST \"${SWARM_UI_DIST_DIR}\")
    set(UI_DEST \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/ui\")
    set(REQUIRE_UI \"${SWARM_REQUIRE_UI}\")
    include(\"${CMAKE_CURRENT_SOURCE_DIR}/copy_ui.cmake\")
")

if(TARGET swarm::process)
    target_link_libraries(swarm PRIVATE swarm::process)
endif()
