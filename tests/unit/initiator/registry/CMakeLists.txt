swarm_add_test(
        NAME registry-states-test
        SOURCES states-test.cpp
        LIBS initiator
)

swarm_add_test(
        NAME node-registry-test
        SOURCES node-registry-test.cpp
        LIBS initiator
)

swarm_add_test(
        NAME registry-observe-test
        SOURCES observe-test.cpp
        LIBS initiator
)

swarm_add_test(
        NAME registry-timeouts-test
        SOURCES timeouts-test.cpp
        LIBS initiator
)

swarm_add_test(
        NAME registry-placement-test
        SOURCES placement-test.cpp
        LIBS initiator
)

swarm_add_test(
    NAME    heartbeat-parser-test
    SOURCES heartbeat-parser-test.cpp
    LIBS    initiator
)