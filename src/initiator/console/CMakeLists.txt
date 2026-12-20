add_library(swarm_console STATIC console.cpp console_reader.cpp)
add_library(swarm::console ALIAS swarm_console)
target_include_directories(swarm_console PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(swarm_console PUBLIC swarm::autopilot swarm::http)
