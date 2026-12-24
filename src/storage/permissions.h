#pragma once
#include <filesystem>
#include "tools/page_actions.h"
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
  // How far the person lets Skink go on a site. A setting that's missing or
  // makes no sense is the ordinary one, never more: acting with their OK.
  struct Acting {
    ActingLevel limit = ActingLevel::WithOk, start = ActingLevel::WithOk;
    bool askBeforeRaising = true;
    bool operator==(const Acting &) const = default;
  };
  // Throws if the settings can't be read: they might have said no.
  Acting acting(const std::string &origin) const;

private:
  static Acting acting(const json &policy, const std::string &origin);
};
