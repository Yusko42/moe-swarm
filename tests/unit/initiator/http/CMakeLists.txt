swarm_add_test(
    NAME    http-server-test
    SOURCES http_server-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    agent-protocol-test
    SOURCES agent-protocol-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    agent-routes-test
    SOURCES agent-routes-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    registry-backend-test
    SOURCES registry-backend-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    state-json-test
    SOURCES state-json-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    static-files-test
    SOURCES static-files-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    chat-routes-test
    SOURCES chat-routes-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    dispatcher-backend-test
    SOURCES dispatcher-backend-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    sse-routes-test
    SOURCES sse-routes-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    static-routes-test
    SOURCES static-routes-test.cpp
    LIBS    initiator
)
