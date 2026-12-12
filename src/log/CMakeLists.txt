find_package(spdlog CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_library(swarm_log STATIC logger.cpp)
add_library(swarm::log ALIAS swarm_log)

target_include_directories(swarm_log PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(swarm_log PUBLIC swarm::types PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json)
target_compile_features(swarm_log PUBLIC cxx_std_20)
