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

swarm_add_test(
        NAME engine-placement-diagnostics-test
        SOURCES placement-diagnostics-test.cpp
        LIBS swarm::engine
)

swarm_add_test(
        NAME engine-generation-handle-test
        SOURCES generation-handle-test.cpp
        LIBS swarm::engine
)

swarm_add_test(
        NAME engine-lifecycle-test
        SOURCES engine-lifecycle-test.cpp
        LIBS swarm::engine swarm::net
)

swarm_add_test(
         NAME engine-gateway-test
         SOURCES engine-gateway-test.cpp
         LIBS swarm::engine swarm::net
)