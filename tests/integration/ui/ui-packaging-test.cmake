cmake_minimum_required(VERSION 3.22)

if(NOT DEFINED SCENARIO OR NOT DEFINED SWARM_SOURCE_DIR OR NOT DEFINED TEST_BINARY_DIR)
    message(FATAL_ERROR "SCENARIO, SWARM_SOURCE_DIR and TEST_BINARY_DIR are required")
endif()

if(NOT DEFINED COPY_UI_SCRIPT)
    set(COPY_UI_SCRIPT "${SWARM_SOURCE_DIR}/src/copy_ui.cmake")
endif()

file(TO_CMAKE_PATH "${SWARM_SOURCE_DIR}" SWARM_SOURCE_DIR)
file(TO_CMAKE_PATH "${TEST_BINARY_DIR}" TEST_BINARY_DIR)
file(TO_CMAKE_PATH "${COPY_UI_SCRIPT}" COPY_UI_SCRIPT)

set(SCENARIO_DIR "${TEST_BINARY_DIR}/${SCENARIO}")
set(WORK_DIR "${SCENARIO_DIR}/work")
set(PROJECT_DIR "${SCENARIO_DIR}/fixture")
set(FIXTURE_BUILD_DIR "${SCENARIO_DIR}/build")
set(FIXTURE_DEST_DIR "${SCENARIO_DIR}/out/ui")
set(FIXTURE_DIST_DIR "${SCENARIO_DIR}/dist")

file(REMOVE_RECURSE "${SCENARIO_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(run_checked)
    execute_process(
        COMMAND ${ARGN}
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
    )
    if(NOT result EQUAL 0)
        message(FATAL_ERROR
            "Command failed (${result}): ${ARGN}\nSTDOUT:\n${output}\nSTDERR:\n${error}")
    endif()
endfunction()

function(run_checked_in_dir directory)
    execute_process(
        COMMAND ${ARGN}
        WORKING_DIRECTORY "${directory}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
    )
    if(NOT result EQUAL 0)
        message(FATAL_ERROR
            "Command failed (${result}) in ${directory}: ${ARGN}\nSTDOUT:\n${output}\nSTDERR:\n${error}")
    endif()
endfunction()

function(run_expect_failure expected_text)
    execute_process(
        COMMAND ${ARGN}
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
    )
    if(result EQUAL 0)
        message(FATAL_ERROR "Command unexpectedly succeeded: ${ARGN}")
    endif()
    set(combined "${output}\n${error}")
    string(FIND "${combined}" "${expected_text}" match_index)
    if(match_index EQUAL -1)
        message(FATAL_ERROR
            "Failure output did not contain '${expected_text}':\n${combined}")
    endif()
endfunction()

function(write_text path content)
    get_filename_component(parent "${path}" DIRECTORY)
    file(MAKE_DIRECTORY "${parent}")
    file(WRITE "${path}" "${content}")
endfunction()

function(assert_file_content path expected)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "Expected file to exist: ${path}")
    endif()
    file(READ "${path}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR
            "Unexpected content in ${path}:\nEXPECTED: ${expected}\nACTUAL: ${actual}")
    endif()
endfunction()

function(set_file_mtime path timestamp)
    if(CMAKE_HOST_UNIX)
        run_checked(touch -d "${timestamp}" "${path}")
    elseif(CMAKE_HOST_WIN32)
        string(REPLACE "'" "''" escaped_path "${path}")
        run_checked(
            powershell -NoProfile -Command
            "(Get-Item -LiteralPath '${escaped_path}').LastWriteTime = [datetime]::Parse('${timestamp}')"
        )
    endif()
endfunction()

function(create_fixture)
    file(MAKE_DIRECTORY "${PROJECT_DIR}")
    file(WRITE "${PROJECT_DIR}/CMakeLists.txt" [=[cmake_minimum_required(VERSION 3.22)
project(ui_packaging_fixture NONE)

add_custom_target(copy-ui ALL
    COMMAND "${CMAKE_COMMAND}"
            "-DUI_DIST=${UI_DIST}"
            "-DUI_DEST=${UI_DEST}"
            "-DREQUIRE_UI=${REQUIRE_UI}"
            -P "${COPY_UI_SCRIPT}"
    VERBATIM
)

install(CODE "
    set(UI_DIST \"${UI_DIST}\")
    set(UI_DEST \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/ui\")
    set(REQUIRE_UI \"${REQUIRE_UI}\")
    include(\"${COPY_UI_SCRIPT}\")
")
]=])
endfunction()

function(configure_fixture require_ui)
    create_fixture()

    set(arguments
        -S "${PROJECT_DIR}"
        -B "${FIXTURE_BUILD_DIR}"
        "-DUI_DIST=${FIXTURE_DIST_DIR}"
        "-DUI_DEST=${FIXTURE_DEST_DIR}"
        "-DREQUIRE_UI=${require_ui}"
        "-DCOPY_UI_SCRIPT=${COPY_UI_SCRIPT}"
    )
    if(DEFINED FIXTURE_GENERATOR AND NOT FIXTURE_GENERATOR STREQUAL "")
        list(APPEND arguments -G "${FIXTURE_GENERATOR}")
    endif()
    if(DEFINED FIXTURE_MAKE_PROGRAM AND NOT FIXTURE_MAKE_PROGRAM STREQUAL "")
        list(APPEND arguments "-DCMAKE_MAKE_PROGRAM=${FIXTURE_MAKE_PROGRAM}")
    endif()

    run_checked("${CMAKE_COMMAND}" ${arguments})
endfunction()

function(build_fixture)
    run_checked("${CMAKE_COMMAND}" --build "${FIXTURE_BUILD_DIR}")
endfunction()

function(install_fixture prefix)
    run_checked("${CMAKE_COMMAND}" --install "${FIXTURE_BUILD_DIR}" --prefix "${prefix}")
endfunction()

function(write_dist_v1)
    write_text("${FIXTURE_DIST_DIR}/index.html"
        "<html><script src=\"./assets/index-old.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-old.css\"></html>")
    write_text("${FIXTURE_DIST_DIR}/assets/index-old.js" "console.log('old');")
    write_text("${FIXTURE_DIST_DIR}/assets/index-old.css" "body { color: red; }")
endfunction()

function(write_dist_v2)
    file(REMOVE_RECURSE "${FIXTURE_DIST_DIR}")
    write_text("${FIXTURE_DIST_DIR}/index.html"
        "<html><script src=\"./assets/index-new.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-new.css\"></html>")
    write_text("${FIXTURE_DIST_DIR}/assets/index-new.js" "console.log('new');")
    write_text("${FIXTURE_DIST_DIR}/assets/index-new.css" "body { color: green; }")
endfunction()

function(unpack_bin_archive prefix output_dir)
    file(REMOVE_RECURSE "${output_dir}")
    file(MAKE_DIRECTORY "${output_dir}")
    set(archive "${output_dir}/swarm.tar")
    run_checked_in_dir("${prefix}" "${CMAKE_COMMAND}" -E tar cf "${archive}" --format=gnutar bin)
    run_checked_in_dir("${output_dir}" "${CMAKE_COMMAND}" -E tar xf "${archive}")
endfunction()

function(assert_dist_v1_copied)
    assert_file_content("${FIXTURE_DEST_DIR}/index.html"
        "<html><script src=\"./assets/index-old.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-old.css\"></html>")
    assert_file_content("${FIXTURE_DEST_DIR}/assets/index-old.js" "console.log('old');")
    assert_file_content("${FIXTURE_DEST_DIR}/assets/index-old.css" "body { color: red; }")
endfunction()

function(assert_dist_v2_copied)
    assert_file_content("${FIXTURE_DEST_DIR}/index.html"
        "<html><script src=\"./assets/index-new.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-new.css\"></html>")
    assert_file_content("${FIXTURE_DEST_DIR}/assets/index-new.js" "console.log('new');")
    assert_file_content("${FIXTURE_DEST_DIR}/assets/index-new.css" "body { color: green; }")
    if(EXISTS "${FIXTURE_DEST_DIR}/assets/index-old.js")
        message(FATAL_ERROR "Stale JavaScript was not removed")
    endif()
    if(EXISTS "${FIXTURE_DEST_DIR}/assets/index-old.css")
        message(FATAL_ERROR "Stale CSS was not removed")
    endif()
endfunction()

if(SCENARIO STREQUAL "vite-before-configure")
    write_dist_v1()
    configure_fixture(OFF)
    build_fixture()
    assert_dist_v1_copied()
elseif(SCENARIO STREQUAL "vite-after-configure")
    configure_fixture(OFF)
    write_dist_v1()
    build_fixture()
    assert_dist_v1_copied()
elseif(SCENARIO STREQUAL "rebuild-updates")
    write_dist_v1()
    configure_fixture(OFF)
    build_fixture()
    assert_dist_v1_copied()

    write_text("${FIXTURE_DIST_DIR}/index.html" "<html>rebuilt</html>")
    write_text("${FIXTURE_DIST_DIR}/assets/index-old.js" "console.log('rebuilt');")
    set_file_mtime("${FIXTURE_DEST_DIR}/index.html" "2030-01-01 00:00:00")
    set_file_mtime("${FIXTURE_DEST_DIR}/assets/index-old.js" "2030-01-01 00:00:00")
    build_fixture()

    assert_file_content("${FIXTURE_DEST_DIR}/index.html" "<html>rebuilt</html>")
    assert_file_content("${FIXTURE_DEST_DIR}/assets/index-old.js" "console.log('rebuilt');")
elseif(SCENARIO STREQUAL "same-timestamp-update")
    write_dist_v1()
    configure_fixture(OFF)
    build_fixture()
    assert_dist_v1_copied()

    write_dist_v2()
    set_file_mtime("${FIXTURE_DIST_DIR}/index.html" "2030-01-01 00:00:00")
    set_file_mtime("${FIXTURE_DEST_DIR}/index.html" "2030-01-01 00:00:00")
    build_fixture()
    assert_dist_v2_copied()
elseif(SCENARIO STREQUAL "stale-assets-removed")
    write_text("${FIXTURE_DIST_DIR}/index.html" "<html>old</html>")
    write_text("${FIXTURE_DIST_DIR}/assets/index-old.js" "old js")
    write_text("${FIXTURE_DIST_DIR}/assets/index-old.css" "old css")
    write_text("${FIXTURE_DIST_DIR}/nested/old/data.txt" "old nested")
    configure_fixture(OFF)
    build_fixture()

    write_dist_v2()
    build_fixture()

    assert_dist_v2_copied()
    if(EXISTS "${FIXTURE_DEST_DIR}/nested")
        message(FATAL_ERROR "Stale nested directory was not removed")
    endif()
elseif(SCENARIO STREQUAL "install")
    write_dist_v1()
    configure_fixture(OFF)
    build_fixture()

    set(prefix "${TEST_BINARY_DIR}/${SCENARIO}/prefix")
    install_fixture("${prefix}")
    assert_file_content("${prefix}/bin/ui/index.html"
        "<html><script src=\"./assets/index-old.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-old.css\"></html>")
    assert_file_content("${prefix}/bin/ui/assets/index-old.js" "console.log('old');")
    assert_file_content("${prefix}/bin/ui/assets/index-old.css" "body { color: red; }")

    write_dist_v2()
    install_fixture("${prefix}")
    assert_file_content("${prefix}/bin/ui/index.html"
        "<html><script src=\"./assets/index-new.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-new.css\"></html>")
    assert_file_content("${prefix}/bin/ui/assets/index-new.js" "console.log('new');")
    assert_file_content("${prefix}/bin/ui/assets/index-new.css" "body { color: green; }")
    if(EXISTS "${prefix}/bin/ui/assets/index-old.js" OR EXISTS "${prefix}/bin/ui/assets/index-old.css")
        message(FATAL_ERROR "Stale assets remained after reinstall")
    endif()

    unpack_bin_archive("${prefix}" "${WORK_DIR}/unpacked")
    assert_file_content("${WORK_DIR}/unpacked/bin/ui/index.html"
        "<html><script src=\"./assets/index-new.js\"></script><link rel=\"stylesheet\" href=\"./assets/index-new.css\"></html>")
    assert_file_content("${WORK_DIR}/unpacked/bin/ui/assets/index-new.js" "console.log('new');")
    assert_file_content("${WORK_DIR}/unpacked/bin/ui/assets/index-new.css" "body { color: green; }")
elseif(SCENARIO STREQUAL "copy-failure-keeps-old")
    write_dist_v1()
    configure_fixture(OFF)
    build_fixture()
    assert_dist_v1_copied()

    file(REMOVE_RECURSE "${FIXTURE_DIST_DIR}")
    write_text("${FIXTURE_DIST_DIR}/assets/index-new.js" "console.log('new');")
    write_text("${FIXTURE_DIST_DIR}/assets/index-new.css" "body { color: green; }")
    file(MAKE_DIRECTORY "${FIXTURE_DIST_DIR}/index.html")

    run_expect_failure("not a regular file"
        "${CMAKE_COMMAND}" --build "${FIXTURE_BUILD_DIR}")
    assert_dist_v1_copied()
elseif(SCENARIO STREQUAL "require-ui-missing")
    configure_fixture(ON)
    run_expect_failure("Web UI is missing" "${CMAKE_COMMAND}" --build "${FIXTURE_BUILD_DIR}")
    run_expect_failure("Web UI is missing"
        "${CMAKE_COMMAND}" --install "${FIXTURE_BUILD_DIR}" --prefix "${WORK_DIR}/prefix")
elseif(SCENARIO STREQUAL "require-ui-optional")
    configure_fixture(OFF)
    build_fixture()
    if(EXISTS "${FIXTURE_DEST_DIR}/index.html")
        message(FATAL_ERROR "UI unexpectedly exists when only the source is missing")
    endif()
elseif(SCENARIO STREQUAL "real-install")
    if(NOT DEFINED REAL_BUILD_DIR OR NOT DEFINED REAL_SOURCE_DIR)
        message(FATAL_ERROR "REAL_BUILD_DIR and REAL_SOURCE_DIR are required")
    endif()
    file(TO_CMAKE_PATH "${REAL_BUILD_DIR}" REAL_BUILD_DIR)
    file(TO_CMAKE_PATH "${REAL_SOURCE_DIR}" REAL_SOURCE_DIR)
    if(NOT EXISTS "${REAL_SOURCE_DIR}/web/dist/index.html")
        message(STATUS "Skipping real install test: web/dist/index.html is absent")
    else()
        set(prefix "${TEST_BINARY_DIR}/${SCENARIO}/prefix")
        run_checked("${CMAKE_COMMAND}" --install "${REAL_BUILD_DIR}" --prefix "${prefix}")
        if(NOT EXISTS "${prefix}/bin/swarm")
            message(FATAL_ERROR "Installed swarm binary is missing")
        endif()
        if(NOT EXISTS "${prefix}/bin/swarm-agent-rpc-launcher")
            message(FATAL_ERROR "Installed RPC launcher is missing")
        endif()
        if(NOT EXISTS "${prefix}/bin/ui/index.html")
            message(FATAL_ERROR "Installed UI index.html is missing")
        endif()
        if(NOT IS_DIRECTORY "${prefix}/bin/ui/assets")
            message(FATAL_ERROR "Installed UI assets directory is missing")
        endif()

        unpack_bin_archive("${prefix}" "${WORK_DIR}/unpacked")
        if(NOT EXISTS "${WORK_DIR}/unpacked/bin/swarm")
            message(FATAL_ERROR "Archive is missing bin/swarm")
        endif()
        if(NOT EXISTS "${WORK_DIR}/unpacked/bin/swarm-agent-rpc-launcher")
            message(FATAL_ERROR "Archive is missing bin/swarm-agent-rpc-launcher")
        endif()
        if(NOT EXISTS "${WORK_DIR}/unpacked/bin/ui/index.html")
            message(FATAL_ERROR "Archive is missing bin/ui/index.html")
        endif()
        if(NOT IS_DIRECTORY "${WORK_DIR}/unpacked/bin/ui/assets")
            message(FATAL_ERROR "Archive is missing bin/ui/assets")
        endif()
    endif()
else()
    message(FATAL_ERROR "Unknown scenario: ${SCENARIO}")
endif()

message(STATUS "Scenario '${SCENARIO}' passed")
