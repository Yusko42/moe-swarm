swarm_add_test(
    NAME auth-test
    SOURCES session-test.cpp sha256-test.cpp
    LIBS swarm::auth
)
