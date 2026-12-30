#pragma once
#include <cstddef>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <set>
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
// STORE/items/suggestions.json. Only the agent adds one, through seed(); an ACP
// client may list, accept or dismiss, never add. key names
// the idea within its source, so a dismissed idea is never offered again even
// as a new suggestion.
//
// The file also keeps the newest picked and cleared ones, for whatever proposes
// suggestions to learn from. That's a record of suggestions, not facts about
// the person, and some of it may be private: nothing here returns it, and it's
// never to be shown as a list. A suggestion left unanswered isn't in it.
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
  // The caller holds Items::locked for all reads and writes below.
  json list(std::size_t limit, const std::set<std::string> &items) const;
  // Writes source's (key, text) seeds, in the order given, in one locked write.
  // Does nothing and returns false if the store has been written before.
  bool seed(const std::string &source,
            const std::vector<std::pair<std::string, std::string>> &seeds);
  // The suggestion's {"text": ...} or {"url": ...}, enough for Items::add().
  // Throws "No such item" if it isn't listed.
  json fields(const std::string &id) const;
  // Both take the suggestion off the list and record which it was, in the same
  // write. A picked idea may be offered again; a dismissed one never is.
  void pick(const std::string &id) const;
  void dismiss(const std::string &id);
};
