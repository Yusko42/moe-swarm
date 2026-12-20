swarm_add_test(
    NAME autopilot-smoke-test
    SOURCES autopilot-smoke-test.cpp
    LIBS swarm::autopilot GTest::gtest
)

swarm_add_test(
    NAME autopilot-state-machine-test
    SOURCES autopilot-state-machine-test.cpp
    LIBS swarm::autopilot swarm::registry swarm::loop swarm::http
)

swarm_add_test(
    NAME autopilot-planner-bridge-test
    SOURCES planner-bridge-test.cpp
    LIBS swarm::autopilot
)

swarm_add_test(
    NAME autopilot-verify-test
    SOURCES autopilot-verify-test.cpp
    LIBS swarm::autopilot swarm::registry
)

swarm_add_test(
    NAME autopilot-rebuild-test
    SOURCES autopilot-rebuild-test.cpp
    LIBS swarm::autopilot swarm::registry swarm::dispatcher swarm::loop
)

target_compile_definitions(autopilot-state-machine-test PRIVATE
    TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/data"
)
target_compile_definitions(autopilot-rebuild-test PRIVATE
    TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/data"
)

swarm_add_test(
    NAME autopilot-loading-timeout-test
    SOURCES loading-timeout-test.cpp
    LIBS swarm::autopilot swarm::registry
)

swarm_add_test(
    NAME autopilot-engine-placement-probe-test
    SOURCES engine-placement-probe-test.cpp
    LIBS swarm::autopilot swarm::registry swarm::engine
)
