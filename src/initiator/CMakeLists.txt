find_package(CLI11 REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)
find_package(tl-expected CONFIG REQUIRED)

add_subdirectory(dispatcher)
add_subdirectory(engine)
add_subdirectory(loop)

add_library(swarm_registry STATIC
    registry/node_registry.cpp
    heartbeat_parser.cpp
)
add_library(swarm::registry ALIAS swarm_registry)
target_include_directories(swarm_registry PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(swarm_registry
    PUBLIC
        swarm::types
        swarm::net
        tl::expected
        nlohmann_json::nlohmann_json
)

add_library(initiator STATIC
    create_options.cpp
    create_command.cpp
)
target_include_directories(initiator PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(initiator
    PUBLIC
        swarm::types
        swarm::net
        swarm::dispatcher
        swarm::registry
        swarm::http
        swarm::autopilot
        swarm::loop
        Boost::boost
        Threads::Threads
        tl::expected
        nlohmann_json::nlohmann_json
    PRIVATE
        swarm::console
        model_profile
        CLI11::CLI11
)

if(TARGET swarm::process)
    target_link_libraries(initiator PRIVATE swarm::process swarm::measure)
endif()

add_subdirectory(http)
add_subdirectory(model_profile)
add_subdirectory(planner)
add_subdirectory(autopilot)
add_subdirectory(console)
