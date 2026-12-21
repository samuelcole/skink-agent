#pragma once
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>

class ChatStore {
  using json = nlohmann::json;
  std::filesystem::path storePath;
  json sessions = json::object();
  std::uint64_t sequence = 0;
  void persist(json next);

public:
  void open(const char *dir);
  json info(const std::string &key, const json &defaults) const;
  json list(const json &p, const json &defaults) const;
  // info() for every session with no committed turn yet (optionally
  // matching cwd), so a caller can decide - by checking each one's task
  // log for a turn_start - whether its first turn has actually started
  // and so belongs in a session list too. Never filtered by a search
  // query: an uncommitted session has no transcript text to match one.
  json emptyEntries(const json &p, const json &defaults) const;
  std::string create(const std::string &providerId, const std::string &cwd);
  const json &turns(const std::string &key, const std::string &cwd) const;
  static std::string receipt(std::string action);
  void importControls(const std::string &key, const json &items);
  void rename(const std::string &key, const std::string &title);
  void erase(const std::string &key);
  void commit(const std::string &sid, const std::string &question,
              const std::string &answer, bool recalled = false);
};
