find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(
        NAME swarm-cli-test
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cli-test.py" "$<TARGET_FILE:swarm>"
    )
    set_tests_properties(swarm-cli-test PROPERTIES TIMEOUT 30)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(SWARM_BUILD_LLAMA AND Python3_Interpreter_FOUND)
        add_test(
            NAME swarm-runtime-package
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/runtime-package-test.py"
                    "${CMAKE_COMMAND}" "${CMAKE_BINARY_DIR}" "$<CONFIG>"
        )
        # cmake --install writes the same install_manifest.txt as the real UI test.
        set_tests_properties(swarm-runtime-package PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
    endif()
    find_package(Threads REQUIRED)
    swarm_add_test(
        NAME cgroup-test
        SOURCES cgroup-test.cpp
        LIBS swarm::process
    )
    swarm_add_test(
        NAME process-test
        SOURCES process-test.cpp
        LIBS swarm::process Threads::Threads
    )

    add_subdirectory(initiator/engine)
    add_subdirectory(initiator/autopilot)
endif()

add_subdirectory(ui)
