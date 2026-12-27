#pragma once
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

// The list exists but can't be read. It's the person's own list, so it's
// never treated as empty and never written over.
struct ItemsUnreadable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The person's to-do list, in STORE/items/items.json, in the order they
// added it. An item is something to get done, whether or not Skink ever
// runs it; sessionId names the chat that ran it, if one did. Items carry
// a UUIDv7 identifier and times, so they're portable like a task log.
class Items {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;

public:
  void open(const std::string &root);
  // True once the list has been written, not merely opened.
  bool everUsed() const;
  // Items on the list, or, with archived, those off it. An item under an
  // archived parent is off the list with it, its own state unchanged.
  json list(bool archived) const;
  // text and/or url, parent, typed (the person typed the text)
  json add(const json &request) const;
  // id; text, url, page, state, sessionId. Text that isn't byPerson is no
  // longer what they typed.
  // first is given the item as saved, with the list locked. If it throws,
  // nothing changes.
  json update(const json &request, bool byPerson,
              const std::function<void(const json &)> &first = {}) const;
  // The item and everything nested under it.
  json branch(const std::string &id) const;
  void remove(const std::string &id) const;
};
