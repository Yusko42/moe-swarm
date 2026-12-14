find_package(CLI11 REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)

add_subdirectory(dispatcher)

add_library(initiator STATIC
    create_options.cpp
    create_command.cpp
    registry/node_registry.cpp
    http/http_server.cpp
    loop/timer_service.cpp
)
target_include_directories(initiator PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(initiator
    PUBLIC
        swarm::types
        swarm::net
        swarm::dispatcher
        Boost::boost
        Threads::Threads
    PRIVATE
        CLI11::CLI11
        nlohmann_json::nlohmann_json
)

if(TARGET swarm::process)
    target_link_libraries(initiator PRIVATE swarm::process)
endif()

add_subdirectory(model_profile)
add_subdirectory(planner)
