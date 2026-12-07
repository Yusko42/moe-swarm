find_package(Threads REQUIRED)

add_library(swarm_process STATIC cgroup.cpp memory_scope.cpp process.cpp spawn.cpp)
add_library(swarm::process ALIAS swarm_process)
target_link_libraries(swarm_process PRIVATE Threads::Threads)
target_include_directories(swarm_process PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_features(swarm_process PUBLIC cxx_std_20)
