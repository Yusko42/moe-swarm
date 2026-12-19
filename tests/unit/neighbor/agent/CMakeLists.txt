find_package(nlohmann_json CONFIG REQUIRED)

add_executable(agent-rpc-fixture rpc-fixture.cpp)
target_compile_features(agent-rpc-fixture PRIVATE cxx_std_20)
swarm_add_test(
        NAME agent-test
        SOURCES agent-test.cpp
        LIBS swarm::agent swarm::auth swarm::log nlohmann_json::nlohmann_json
)
target_compile_definitions(agent-test PRIVATE RPC_FIXTURE_PATH="$<TARGET_FILE:agent-rpc-fixture>" RPC_LAUNCHER_PATH="$<TARGET_FILE:swarm-agent-rpc-launcher>")
add_dependencies(agent-test agent-rpc-fixture)
