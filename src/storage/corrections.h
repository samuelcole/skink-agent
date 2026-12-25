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
  // The memory `before` is now `after`, dated `at`. Its tasks go along with
  // these.
  void move(const std::string &before, const std::string &after,
            const std::string &at, const std::vector<std::string> &tasks) const;
  // The memories corrected since this task had them, newest first.
  struct Corrected {
    std::string memory, at;
    // An id somewhere above it in the list, to start looking from, or empty.
    std::string below;
  };
  std::vector<Corrected> of(const std::string &task) const;
  void place(const std::string &memory, const std::string &below) const;
  // Whether the memory is out of the list: nobody is told of it until it's back.
  void gone(const std::string &memory, bool is) const;
  // For a deleted task. Never throws.
  void forget(const std::string &task) const;
};
