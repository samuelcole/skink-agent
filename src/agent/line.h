#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <set>

// The tasks waiting for one AI, which only so many can use at a time. A place
// is kept until it's left, so whoever has one never waits again meanwhile.
class Line {
  const std::size_t places;
  mutable std::mutex guard;
  std::condition_variable moved;
  std::uint64_t serial = 0, background = 0;
  std::atomic_bool *yield = nullptr;
  std::deque<std::uint64_t> ahead, waiting;
  std::set<std::uint64_t> having;
  void advance() {
    while (having.size() < places && !(ahead.empty() && waiting.empty())) {
      auto &next = ahead.empty() ? waiting : ahead;
      having.insert(next.front());
      next.pop_front();
    }
    moved.notify_all();
  }

public:
  explicit Line(std::size_t places) : places(places) {}
  // Never 0. first: ahead of everyone who waits, except those who came first
  // the same way, and of nobody who has a place.
  std::uint64_t join(bool first = false) {
    std::lock_guard lock(guard);
    if (yield)
      *yield = true;
    const auto ticket = ++serial;
    (first ? ahead : waiting).push_back(ticket);
    advance();
    return ticket;
  }
  // Optional work never queues. Its owner keeps stop alive until leave(),
  // and gives the place back only after the request has actually stopped.
  std::uint64_t joinIfIdle(std::atomic_bool &stop) {
    std::lock_guard lock(guard);
    if (!having.empty() || stop)
      return 0;
    having.insert(++serial);
    yield = &stop;
    return background = serial;
  }
  bool has(std::uint64_t ticket) const {
    std::lock_guard lock(guard);
    return having.contains(ticket);
  }
  // Whether the place came before stop was set. In short steps, because nothing
  // announces that.
  bool wait(std::uint64_t ticket, const std::atomic_bool &stop) {
    std::unique_lock lock(guard);
    while (!having.contains(ticket) && !stop)
      moved.wait_for(lock, std::chrono::milliseconds(20));
    return !stop;
  }
  // Has or waits for a place: either way it's gone.
  void leave(std::uint64_t ticket) {
    std::lock_guard lock(guard);
    if (ticket == background)
      yield = nullptr;
    having.erase(ticket);
    std::erase(ahead, ticket);
    std::erase(waiting, ticket);
    advance();
  }
  bool empty() const {
    std::lock_guard lock(guard);
    return having.empty() && ahead.empty() && waiting.empty();
  }
};
