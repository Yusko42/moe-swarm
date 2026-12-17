add_library(swarm_loop STATIC
    timer_service.cpp
)
add_library(swarm::loop ALIAS swarm_loop)

target_include_directories(swarm_loop PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")

target_link_libraries(swarm_loop
    PUBLIC
        swarm::types
    PRIVATE
        Boost::boost
)

target_compile_features(swarm_loop PUBLIC cxx_std_20)