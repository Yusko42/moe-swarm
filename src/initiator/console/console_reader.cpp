#include <fcntl.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cerrno>
#include <exception>
#include <string>
#include <system_error>

#include "console/console.hpp"

namespace swarm::initiator::console {
namespace {
namespace asio = boost::asio;

asio::awaitable<void> read_commands(EventLoop& loop, asio::posix::stream_descriptor input) {
    std::string pending;
    for (;;) {
        boost::system::error_code error;
        const auto count = co_await asio::async_read_until(input, asio::dynamic_buffer(pending), '\n',
                                                           asio::redirect_error(asio::use_awaitable, error));
        if (error == asio::error::eof) {
            if (!pending.empty()) {
                loop.post(ConsoleCommand{std::move(pending)});
            }
            loop.post(ShutdownRequested{});
            co_return;
        }
        if (error) {
            throw boost::system::system_error(error, "Ошибка чтения stdin");
        }

        auto line = pending.substr(0, count - 1);
        pending.erase(0, count);
        if (line.ends_with('\r')) {
            line.pop_back();
        }
        loop.post(ConsoleCommand{std::move(line)});
    }
}

}  // namespace

void ConsoleReader::start(int input_fd) {
    asio::posix::stream_descriptor input{loop_.ioc()};
    const int fd = ::fcntl(input_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), "stdin");
    }
    boost::system::error_code error;
    input.assign(fd, error);
    if (error) {
        ::close(fd);
        throw boost::system::system_error(error, "stdin");
    }
    asio::co_spawn(loop_.ioc(), read_commands(loop_, std::move(input)), [](const std::exception_ptr& failure) {
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

}  // namespace swarm::initiator::console
