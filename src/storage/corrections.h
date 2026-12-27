#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Which tasks hold a fact that the person has since corrected in their list of
// what Skink remembers, in STORE/memory-corrections.json. Only ids and dates:
// the words are the memory service's, which knows whether the memory still
// stands. What can't be read counts as empty.
class Corrections {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;

public:
  void open(const std::string &root);
  // An edit is about to be sent. Its answer can be lost though it was saved, so
  // its date is written down first: the new memory is found by it. Returns the
  // name it has here until then.
  std::string begin(const std::string &memory, const std::string &at,
                    const std::vector<std::string> &tasks) const;
  // It was saved: the memory is now `after`. Its tasks go along.
  void saved(const std::string &edit, const std::string &after) const;
  void dropped(const std::string &edit) const;
  // The memories corrected since this task had them, newest first.
  struct Corrected {
    std::string memory, at;
    // An id somewhere above it in the list, to start looking from, or empty.
    std::string below;
    // Not known to be saved: `memory` is only its name here, and this is the id
    // of the memory it was to replace. Empty once it's known.
    std::string replaces;
  };
  std::vector<Corrected> of(const std::string &task) const;
  void place(const std::string &memory, const std::string &below) const;
  // It wasn't found below its place. It may have moved up, so the next look is
  // from the top, and only a second miss counts: it's out of the list then, and
  // nobody is told of it until it's back.
  void missed(const std::string &memory) const;
  void back(const std::string &memory) const;
  // Something was saved, which can bring a forgotten one back: look once more.
  void again() const;
  // For a deleted task. Never throws.
  void forget(const std::string &task) const;
};
