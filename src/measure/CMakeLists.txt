find_package(Threads REQUIRED)

add_library(swarm_measure STATIC memory.cpp cpu.cpp timing.cpp)
add_library(swarm::measure ALIAS swarm_measure)
target_include_directories(swarm_measure PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(swarm_measure PUBLIC swarm::types swarm::process PRIVATE Threads::Threads)
target_compile_features(swarm_measure PUBLIC cxx_std_20)
