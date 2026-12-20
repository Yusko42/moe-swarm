set(UI_TEST_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/ui-packaging-test.cmake")
set(UI_TEST_GENERATOR "${CMAKE_GENERATOR}")
set(UI_TEST_MAKE_PROGRAM "${CMAKE_MAKE_PROGRAM}")

function(swarm_add_ui_packaging_test scenario)
    add_test(
        NAME "ui-packaging-${scenario}"
        COMMAND "${CMAKE_COMMAND}"
            "-DSCENARIO=${scenario}"
            "-DSWARM_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
            "-DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DFIXTURE_GENERATOR=${UI_TEST_GENERATOR}"
            "-DFIXTURE_MAKE_PROGRAM=${UI_TEST_MAKE_PROGRAM}"
            -P "${UI_TEST_SCRIPT}"
    )
    set_tests_properties("ui-packaging-${scenario}" PROPERTIES TIMEOUT 120)
endfunction()

foreach(scenario IN ITEMS
        vite-before-configure
        vite-after-configure
        rebuild-updates
        same-timestamp-update
        stale-assets-removed
        copy-failure-keeps-old
        install
        require-ui-missing
        require-ui-optional)
    swarm_add_ui_packaging_test("${scenario}")
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
        AND EXISTS "${PROJECT_SOURCE_DIR}/web/dist/index.html")
    add_test(
        NAME ui-packaging-real-install
        COMMAND "${CMAKE_COMMAND}"
            "-DSCENARIO=real-install"
            "-DSWARM_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
            "-DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DREAL_BUILD_DIR=${CMAKE_BINARY_DIR}"
            "-DREAL_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
            -P "${UI_TEST_SCRIPT}"
    )
    set_tests_properties(ui-packaging-real-install PROPERTIES TIMEOUT 120)
endif()
