#pragma once
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>

// Agent-held UI preferences, portable like a memory record: a minted
// identifier that never changes across revisions. No rev hash is kept
// here - an OMP export mints its own, in its own canonical form, over
// whatever it exports. Preferences grant nothing, so unlike Permissions
// this is reachable from the main process too, not just --setup, and is
// safe to call more than once per process.
class Preferences {
  using json = nlohmann::json;
  std::filesystem::path file;
  json load() const;

public:
  void open(const std::string &root);
  // Not const: a first call can mint and persist the identifier (a real
  // disk side effect), though it never touches this object's own state.
  json read();                             // {revision, identifier, updated_at, values}
  json replace(const json &request) const; // {revision, identifier, updated_at, values}
};
