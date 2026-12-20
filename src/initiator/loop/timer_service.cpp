#include "loop/timer_service.hpp"

#include <boost/asio/steady_timer.hpp>
#include <unordered_map>
#include <utility>

namespace swarm::initiator {

struct TimerService::Context {
    explicit Context(EventLoop* l) : loop(l) {}
    // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
    // Private implementation detail of TimerService
    EventLoop* loop;
    std::unordered_map<std::uint64_t, std::shared_ptr<boost::asio::steady_timer>> timers;
    std::uint64_t next_id = 1;
    // NOLINTEND(misc-non-private-member-variables-in-classes)
};

TimerService::TimerService(EventLoop& loop) : ctx_(std::make_shared<Context>(&loop)) {}

TimerService::~TimerService() = default;

std::uint64_t TimerService::schedule(std::chrono::steady_clock::duration delay, Event event) {
    auto ctx = ctx_;  // strong ref: safe even if ~TimerService races schedule()
    const auto id = ctx->next_id++;
    if (auto* expired = std::get_if<TimerExpired>(&event)) {
        expired->timer_id = id;
    }
    auto timer = std::make_shared<boost::asio::steady_timer>(ctx->loop->ioc(), delay);
    std::weak_ptr<Context> weak_ctx = ctx;
    timer->async_wait([weak_ctx, id, e = std::move(event)](const boost::system::error_code& ec) mutable {
        auto ctx_locked = weak_ctx.lock();
        if (!ctx_locked) {
            return;  // TimerService destroyed; nothing to clean up.
        }
        ctx_locked->timers.erase(id);
        if (!ec) {
            ctx_locked->loop->post(std::move(e));
        }
    });
    ctx->timers.emplace(id, std::move(timer));
    return id;
}

bool TimerService::cancel(std::uint64_t timer_id) {
    auto ctx = ctx_;
    const auto it = ctx->timers.find(timer_id);
    if (it == ctx->timers.end()) {
        return false;
    }
    it->second->cancel();
    ctx->timers.erase(it);
    return true;
}

}  // namespace swarm::initiator