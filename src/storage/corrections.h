#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Which tasks said or answered with a fact that the person has since corrected in
// their list of what Skink remembers, in STORE/memory-corrections.json. Only
// ids: the words are the memory service's, which knows whether the memory still
// stands. What can't be read counts as empty, since nothing else is lost.
class Corrections {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;

public:
  void open(const std::string &root);
  // The memory `before` is now `after`. Its tasks go along, and `task` is one
  // more, unless it's empty.
  void move(const std::string &before, const std::string &after,
            const std::string &task) const;
  void add(const std::string &memory, const std::string &task) const;
  // The memories corrected since this task had them.
  std::vector<std::string> of(const std::string &task) const;
  void forget(const std::string &task) const;
};
