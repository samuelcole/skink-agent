#pragma once
#include <cstddef>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// The suggestions list exists but can't be read. Like the item list, it's
// never treated as empty and never written over.
struct SuggestionsUnreadable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// Things Skink offers the person that aren't on their list yet, in
// STORE/items/suggestions.json. Only the agent proposes one, through propose()
// or seed(); an ACP client may list, accept or dismiss, never add. key names
// the idea within its source, so a dismissed idea is never offered again even
// as a new suggestion.
class Suggestions {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;

public:
  void open(const std::string &root);
  // True once the store has been written, not merely opened.
  bool everUsed() const;
  // Newest first, at most limit. Each has identifier, source, text or url,
  // reason if it has one, and created_at; never the internal key.
  json list(std::size_t limit) const;
  // fields is {"text": ...} or {"url": ...}. False when the idea was already
  // dismissed or is already offered.
  bool propose(const std::string &source, const std::string &key,
               const json &fields, const std::optional<std::string> &reason);
  // Writes source's (key, text) seeds, in the order given, in one locked write.
  // Does nothing and returns false if the store has been written before.
  bool seed(const std::string &source,
            const std::vector<std::pair<std::string, std::string>> &seeds);
  // The suggestion's {"text": ...} or {"url": ...}, enough for Items::add().
  // Throws "No such item" if it isn't listed.
  json fields(const std::string &id) const;
  // Takes the suggestion off the list without dismissing its idea.
  void remove(const std::string &id);
  void dismiss(const std::string &id);
};
