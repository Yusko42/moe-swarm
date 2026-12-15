swarm_add_test(
        NAME engine-launch-config-test
        SOURCES launch-config-test.cpp
        LIBS swarm::engine
)

swarm_add_test(
        NAME engine-completion-stream-test
        SOURCES completion-stream-test.cpp
        LIBS swarm::engine
)