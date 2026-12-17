swarm_add_test(
    NAME autopilot-smoke-test
    SOURCES autopilot-smoke-test.cpp
    LIBS swarm::autopilot GTest::gtest
)

swarm_add_test(
    NAME autopilot-state-machine-test
    SOURCES autopilot-state-machine-test.cpp
    LIBS swarm::autopilot swarm::registry swarm::loop
)