swarm_add_test(
    NAME    chat-request-test
    SOURCES chat-request-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    chat-event-test
    SOURCES chat-event-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    dispatcher-queue-test
    SOURCES dispatcher-queue-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    dispatcher-idempotency-test
    SOURCES dispatcher-idempotency-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    dispatcher-generation-test
    SOURCES dispatcher-generation-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    dispatcher-cancel-test
    SOURCES dispatcher-cancel-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    dispatcher-recovery-test
    SOURCES dispatcher-recovery-test.cpp
    LIBS    swarm_dispatcher
)

swarm_add_test(
    NAME    dispatcher-events-test
    SOURCES dispatcher-events-test.cpp
    LIBS    swarm_dispatcher
)
