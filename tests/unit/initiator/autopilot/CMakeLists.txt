swarm_add_test(
    NAME autopilot-smoke-test
    SOURCES autopilot-smoke-test.cpp
    LIBS swarm::autopilot GTest::gtest
)