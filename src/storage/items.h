#pragma once
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

// The list exists but can't be read. It's the person's own list, so it's
// never treated as empty and never written over.
struct ItemsUnreadable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class ChatStore;
class Drafts;

// The chats checked by the caller before removing a branch.
struct Removal {
  // Only the scripted provider installs a crash-test checkpoint.
  static inline void (*checkpoint)(const char *) = nullptr;
  const Drafts &drafts;
  const std::string &root;
  nlohmann::json branch;
  std::map<std::string, ChatStore *> chats;

  void commit(const std::filesystem::path &list, const std::string &data) const;
  void publish(const std::filesystem::path &list, const std::string &data) const;
};

// The person's to-do list, in STORE/items/items.json, in the order they
// added it. An item is something to get done, whether or not Skink ever
// runs it; sessionId names the chat that ran it, if one did. Items carry
// a UUIDv7 identifier and times, so they're portable like a task log.
class Items {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;
  // Copies in chat stores use only recoverPending, which must never wait
  // for a local lock while holding later locks.
  struct Gate {
    std::mutex local;
    std::atomic_bool reader{false};
    std::chrono::milliseconds grace{250}; // only the ACP reader changes this
  };
  std::shared_ptr<Gate> gate = std::make_shared<Gate>();

public:
  void open(const std::string &root);
  // Callers can have a lock that the list's own comes before, so this never
  // waits for that one. Whoever has the list recovers first, or is the removal.
  // Throws Held if another process still has the list after that long.
  // The clock's own unit: the most milliseconds there are don't fit in it.
  void recoverPending(std::chrono::steady_clock::duration longest =
                          std::chrono::steady_clock::duration::max()) const;
  static constexpr std::chrono::milliseconds kLongestWait{3000};
  struct Held : std::runtime_error {
    Held() : runtime_error("Another process has the list") {}
  };
  bool removalPending() const;
  // Recovery and the reads that depend on it share the writers' lock.
  void locked(const std::function<void()> &operation) const;
  void readForTurn(const std::atomic_bool &stop,
                   const std::function<void()> &operation) const;
  // True once the list has been written, not merely opened.
  bool everUsed() const;
  // Items on the list, or, with archived, those off it. An item under an
  // archived parent is off the list with it, its own state unchanged.
  json list(bool archived) const;
  // text and/or url, parent, typed (the person typed the text)
  json add(const json &request) const;
  json addLocked(const json &request, const std::string &identifier) const;
  std::set<std::string> identifiersLocked() const;
  // id; text, url, page, state, sessionId. Text that isn't byPerson is no
  // longer what they typed.
  json updateLocked(const json &request, bool byPerson) const;
  // The item and everything nested under it.
  json branch(const std::string &id) const;
  void removeLocked(const std::string &id, const Removal &removal) const;
};
