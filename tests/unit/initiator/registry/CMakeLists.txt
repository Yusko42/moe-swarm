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
        NAME node-registry-observe-test
        SOURCES node-registry-observe-test.cpp
        LIBS initiator
)