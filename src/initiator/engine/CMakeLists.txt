add_library(swarm_engine STATIC
    src/launch_config.cpp
)
add_library(swarm::engine ALIAS swarm_engine)

target_include_directories(swarm_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(swarm_engine
    PUBLIC
        swarm::types
)
target_compile_features(swarm_engine PUBLIC cxx_std_20)