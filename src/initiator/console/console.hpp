#pragma once

#include <unistd.h>

#include <iosfwd>
#include <string_view>

#include "loop/event_loop.hpp"

namespace swarm::initiator {
namespace autopilot {
class Autopilot;
}
namespace http {
class StateProvider;
struct StateSnapshot;
}  // namespace http

namespace console {

// The loop owns the pending read. The caller retains ownership of input_fd.
class ConsoleReader {
   public:
    explicit ConsoleReader(EventLoop& loop) : loop_(loop) {}
    void start(int input_fd = STDIN_FILENO);

   private:
    EventLoop& loop_;
};

void write_message(std::ostream& out, std::string_view message);
void print_nodes(std::ostream& out, const http::StateSnapshot& status);

// Called only by the EventLoop dispatcher.
void handle_command(const ConsoleCommand& command, autopilot::Autopilot& pilot, const http::StateProvider& state,
                    std::ostream& out);

}  // namespace console
}  // namespace swarm::initiator
