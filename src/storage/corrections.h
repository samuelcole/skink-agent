#pragma once
#include <filesystem>
#include <map>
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
  // The memory `before` is now `after`, dated `at`. Its tasks go along with
  // these.
  void move(const std::string &before, const std::string &after,
            const std::string &at, const std::vector<std::string> &tasks) const;
  // The memories corrected since this task had them, with their dates.
  std::map<std::string, std::string> of(const std::string &task) const;
  // Whether the memory is out of the list: nobody is told of it until it's back.
  void gone(const std::string &memory, bool is) const;
  // For a deleted task. Never throws.
  void forget(const std::string &task) const;
};
