add_executable(swarm-agent-rpc-launcher rpc_launcher.cpp)
target_compile_features(swarm-agent-rpc-launcher PRIVATE cxx_std_20)
set_target_properties(swarm-agent-rpc-launcher PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

find_package(nlohmann_json CONFIG REQUIRED)

add_library(swarm_agent STATIC agent.cpp protocol.cpp rpc_process.cpp)
add_library(swarm::agent ALIAS swarm_agent)
add_dependencies(swarm_agent swarm-agent-rpc-launcher)
target_include_directories(swarm_agent PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(swarm_agent PUBLIC swarm::net swarm::types PRIVATE swarm::process swarm::auth swarm::log nlohmann_json::nlohmann_json)
target_compile_features(swarm_agent PUBLIC cxx_std_20)
