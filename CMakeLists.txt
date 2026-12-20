cmake_minimum_required(VERSION 3.22)

project(moe-swarm
    VERSION 0.0.1
    DESCRIPTION "Distributed systems and the launch of large Mixture-of-Experts architecture language models on PCs"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# All objects linked into swarm must see the same Boost.Asio overloads.
add_compile_definitions(BOOST_ASIO_NO_DEPRECATED)

option(SWARM_WERROR "Treat compiler warnings as errors" OFF)
option(SWARM_BUILD_TESTS "Build tests" ON)
option(SWARM_BUILD_LLAMA "Build llama.cpp tools" ON)

if(MSVC)
    add_compile_options(/W4)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()


if(SWARM_WERROR)
    message(STATUS "SWARM_WERROR: warnings are treated as errors")
    if(MSVC)
        add_compile_options(/WX)
    else()
        add_compile_options(-Werror)
    endif()
endif()

if(SWARM_BUILD_LLAMA)
    include(ExternalProject)

    set(LLAMA_CPP_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/llama")
    set(LLAMA_CPP_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/llama_cpp_build")

    ExternalProject_Add(llama_cpp_project
        SOURCE_DIR          "${LLAMA_CPP_SOURCE_DIR}"
        BINARY_DIR          "${LLAMA_CPP_BINARY_DIR}"
        CMAKE_ARGS
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_BUILD_RPATH_USE_ORIGIN=ON
            -DGGML_RPC=ON
            -DGGML_BACKEND_DL=ON
            -DGGML_CPU_ALL_VARIANTS=ON
            -DGGML_NATIVE=OFF
            -DLLAMA_BUILD_TESTS=OFF
            -DLLAMA_BUILD_EXAMPLES=OFF
            -DCMAKE_CXX_COMPILER_LAUNCHER:STRING=${CMAKE_CXX_COMPILER_LAUNCHER}
            -DCMAKE_C_COMPILER_LAUNCHER:STRING=${CMAKE_C_COMPILER_LAUNCHER}
        UPDATE_COMMAND      ""
        BUILD_COMMAND       ${CMAKE_COMMAND} --build <BINARY_DIR> --target llama-server ggml-rpc-server llama-cli
        INSTALL_COMMAND     ""
        BUILD_BYPRODUCTS
            "${LLAMA_CPP_BINARY_DIR}/bin/llama-cli"
            "${LLAMA_CPP_BINARY_DIR}/bin/llama-server"
            "${LLAMA_CPP_BINARY_DIR}/bin/ggml-rpc-server"
    )

    # Keep the dlopen modules next to the servers, including versioned symlinks.
    install(PROGRAMS
        "${LLAMA_CPP_BINARY_DIR}/bin/llama-server"
        "${LLAMA_CPP_BINARY_DIR}/bin/ggml-rpc-server"
        DESTINATION bin)
    install(DIRECTORY "${LLAMA_CPP_BINARY_DIR}/bin/" DESTINATION bin
        USE_SOURCE_PERMISSIONS FILES_MATCHING
        PATTERN "libggml*.so*" PATTERN "libllama*.so*" PATTERN "libmtmd.so*")
endif()

add_subdirectory(src ${CMAKE_CURRENT_BINARY_DIR}/bin)
if(SWARM_BUILD_LLAMA)
    add_dependencies(swarm llama_cpp_project)
endif()

if(SWARM_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(CMAKE_EXPORT_COMPILE_COMMANDS)
    add_custom_target(copy_compile_commands ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                "${CMAKE_SOURCE_DIR}/compile_commands.json"
        COMMENT "Copying compile_commands.json to source root"
        VERBATIM
    )
endif()
