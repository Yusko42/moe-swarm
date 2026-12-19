add_subdirectory(registry)
add_subdirectory(console)
add_subdirectory(engine)

swarm_add_test(
    NAME    create-options-test
    SOURCES create-options-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    event-loop-test
    SOURCES event-loop-test.cpp
    LIBS    initiator
)

swarm_add_test(
    NAME    timer-service-test
    SOURCES timer-service-test.cpp
    LIBS    initiator
)

add_subdirectory(dispatcher)
add_subdirectory(http)
add_subdirectory(autopilot) 
