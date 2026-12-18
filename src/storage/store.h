#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>

class ChatStore {
  using json = nlohmann::json;
  std::filesystem::path storePath;
  json sessions = json::object();

public:
  void open(const char *dir);
  json info(const std::string &key, const json &defaults) const;
  json list(const json &p, const json &defaults) const;
  std::string create(const std::string &providerId, const std::string &cwd);
  const json &turns(const std::string &key, const std::string &cwd) const;
  void commit(const std::string &sid, const std::string &question,
              const std::string &answer);
};
