swarm_add_test(
        NAME net-asio-smoke-test
        SOURCES asio-smoke-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-error-test
        SOURCES error-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-endpoint-test
        SOURCES endpoint-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-http-types-test
        SOURCES http-types-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-router-test
        SOURCES router-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-sse-encode-test
        SOURCES sse-encode-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-sse-parse-test
        SOURCES sse-parse-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-rate-limiter-test
        SOURCES rate-limiter-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-subnet-test
        SOURCES subnet-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-async-semaphore-test
        SOURCES async-semaphore-test.cpp
        LIBS swarm_net
)

swarm_add_test(
        NAME net-http-loopback-test
        SOURCES http-loopback-test.cpp
        LIBS swarm_net
)
