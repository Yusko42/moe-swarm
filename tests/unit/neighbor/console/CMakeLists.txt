swarm_add_test(
        NAME join-options-test
        SOURCES join-options-test.cpp
        LIBS neighbor
)

swarm_add_test(
        NAME neighbor-console-test
        SOURCES console-test.cpp
        LIBS neighbor
)
