#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

// The words exist but can't be read. Like the item list, they're never
// treated as empty and never written over.
struct DraftsUnreadable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// What the person has typed and not sent, in STORE/items/drafts.json: the box
// for a new item, and one reply for each item. It's apart from the list so
// that typing never rewrites that, and nothing here reaches a model.
class Drafts {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;

public:
  void open(const std::string &root);
  // {"new": text, "items": {id: text}}, without a box that's empty.
  json read() const;
  // Empty text clears. An empty id is the box for a new item; the caller
  // checks that any other is on the list.
  void set(const std::string &id, const std::string &text) const;
  void remove(const std::vector<std::string> &ids) const;
};
