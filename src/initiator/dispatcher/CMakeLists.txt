add_library(swarm_dispatcher STATIC
    src/chat_dispatcher.cpp
    src/chat_event.cpp
    src/chat_request.cpp
    src/sse_chat_sink.cpp
    src/uuid.cpp
)
add_library(swarm::dispatcher ALIAS swarm_dispatcher)

target_include_directories(swarm_dispatcher PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(swarm_dispatcher
    PUBLIC
        swarm::types
        swarm::net
        nlohmann_json::nlohmann_json
)
