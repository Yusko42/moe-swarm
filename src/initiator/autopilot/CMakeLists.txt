find_package(tl-expected CONFIG REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)

add_library(swarm_autopilot STATIC
    src/autopilot.cpp
    src/detail/planner_bridge.cpp
    src/engine_placement_probe.cpp
)
add_library(swarm::autopilot ALIAS swarm_autopilot)

target_include_directories(swarm_autopilot
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
)

target_link_libraries(swarm_autopilot
    PUBLIC
        swarm::types
        swarm::registry
        swarm::dispatcher
        swarm::engine
        swarm::planner
        swarm::process
        swarm::loop
        model_profile
        tl::expected
        Boost::boost
        Threads::Threads
    PRIVATE
        swarm::net
)

target_compile_features(swarm_autopilot PUBLIC cxx_std_20)