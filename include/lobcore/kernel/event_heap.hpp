#pragma once

#include <cstddef>
#include <queue>
#include <vector>

#include <lobcore/kernel/event.hpp>

namespace lobcore {

// (time, kind_order, seq) の辞書順で最小のイベントを先に返す。
class EventHeap {
 public:
  [[nodiscard]] bool empty() const noexcept { return heap_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return heap_.size(); }

  const Event& top() const { return heap_.top(); }

  void push(Event event) { heap_.push(std::move(event)); }

  void pop() { heap_.pop(); }

  [[nodiscard]] std::vector<Event> ordered_events() const {
    auto copy = heap_;
    std::vector<Event> result;
    result.reserve(copy.size());
    while (!copy.empty()) { result.push_back(copy.top()); copy.pop(); }
    return result;
  }

  bool drop_pending_order(std::uint64_t seq) {
    auto copy = heap_;
    decltype(heap_) kept;
    bool removed = false;
    while (!copy.empty()) {
      const auto& event = copy.top();
      const auto* delivery = std::get_if<OrderDelivery>(&event.body);
      if (event.seq == seq && delivery && std::holds_alternative<AddLimit>(delivery->msg)) {
        removed = true;
      } else { kept.push(event); }
      copy.pop();
    }
    if (removed) heap_.swap(kept);
    return removed;
  }

  void clear() {
    while (!heap_.empty()) {
      heap_.pop();
    }
  }

 private:
  struct LaterFirst {
    bool operator()(const Event& a, const Event& b) const noexcept {
      return event_less(b, a);
    }
  };

  std::priority_queue<Event, std::vector<Event>, LaterFirst> heap_;
};

}  // namespace lobcore
