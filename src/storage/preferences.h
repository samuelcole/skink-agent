#pragma once
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>

// Agent-held UI preferences, portable like a memory record: a minted
// identifier that never changes, and a rev hash over the current values so
// an export can tell revisions apart. Preferences grant nothing, so unlike
// Permissions this is reachable from the main process too, not just
// --setup, and is safe to call more than once per process.
class Preferences {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;
  static std::string hash(const std::string &identifier, std::uint64_t revision,
                          const json &values);

public:
  void open(const std::string &root);
  json read() const;                 // {revision, values}
  json replace(const json &request) const; // {revision, values}
};
