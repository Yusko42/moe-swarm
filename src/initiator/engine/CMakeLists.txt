find_package(nlohmann_json CONFIG REQUIRED)
find_package(tl-expected CONFIG REQUIRED)

add_library(swarm_engine STATIC
    src/launch_config.cpp
    src/placement_diagnostics.cpp
    src/completion_stream.cpp
    src/generation_handle.cpp
    src/engine.cpp
)
add_library(swarm::engine ALIAS swarm_engine)

target_include_directories(swarm_engine PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_link_libraries(swarm_engine
    PUBLIC
        swarm::types
        swarm::net
        swarm::dispatcher
        nlohmann_json::nlohmann_json
        tl::expected
    PRIVATE
        swarm::process
)
target_compile_features(swarm_engine PUBLIC cxx_std_20)