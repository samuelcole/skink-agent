#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>

class Permissions {
  using json = nlohmann::json;
  std::filesystem::path file;

public:
  void open(const std::string &root);
  json read() const;
  json replace(const json &request) const;
  enum class Decision { Ask, Allow, Refuse };
  Decision decide(const json &tool) const;
};
