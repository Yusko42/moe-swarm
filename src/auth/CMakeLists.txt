add_library(swarm_auth STATIC session.cpp sha256.cpp)
add_library(swarm::auth ALIAS swarm_auth)

target_include_directories(swarm_auth PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_include_directories(swarm_auth SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/picosha2")
target_link_libraries(swarm_auth PUBLIC swarm::types)
target_compile_features(swarm_auth PUBLIC cxx_std_20)
