#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <ranges>

#include "types/types.hpp"

namespace swarm::initiator::dispatcher::detail {

class RequestQueue {
   public:
    [[nodiscard]] bool empty() const { return queue_.empty(); }
    [[nodiscard]] std::size_t size() const { return queue_.size(); }

    void push(types::RequestId id) { queue_.push_back(id); }

    [[nodiscard]] types::RequestId front() const { return queue_.front(); }

    void pop() { queue_.pop_front(); }

    bool remove(const types::RequestId& id) {
        const auto it = std::ranges::find(queue_, id);
        if (it == queue_.end()) {
            return false;
        }
        queue_.erase(it);
        return true;
    }

    void clear() { queue_.clear(); }

    [[nodiscard]] const std::deque<types::RequestId>& items() const { return queue_; }

   private:
    std::deque<types::RequestId> queue_;
};

}  // namespace swarm::initiator::dispatcher::detail
