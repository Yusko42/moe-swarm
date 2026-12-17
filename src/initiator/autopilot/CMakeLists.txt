add_library(swarm_autopilot STATIC
    src/autopilot.cpp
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
    PRIVATE
        swarm::loop
)

target_compile_features(swarm_autopilot PUBLIC cxx_std_20)