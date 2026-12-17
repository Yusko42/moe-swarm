find_package(nlohmann_json CONFIG REQUIRED)

swarm_add_test(
    NAME log-test
    SOURCES logger-test.cpp
    LIBS swarm::log nlohmann_json::nlohmann_json
)
