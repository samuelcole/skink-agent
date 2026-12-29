#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Off unless the launcher sets SKINK_VISITS=1.
bool visitsOn();

// The sites the person visits, and when. The browser says so (skink/visits),
// never a page. One visit a day for each site, for 90 days.
//
// These aren't in the memory service: it hides what's forgotten but keeps it on
// disk, and clearing the browser's history has to erase. Only a model on this
// computer is ever told of them.
class Visits {
  struct Visit {
    std::string site;
    int64_t at; // milliseconds, as in the browser's own history
  };
  std::filesystem::path path;
  mutable std::mutex changing;
  bool compared = false;
  std::vector<Visit> read() const;
  void save(const std::vector<Visit> &visits) const;

public:
  void open(const std::string &root);
  // Whether it was kept. A second one that day isn't.
  bool keep(const std::string &site, int64_t at) const;
  // [{site, at}], oldest first.
  nlohmann::json list() const;
  // Erases the visits the browser's history no longer has. The browser asks at
  // each start, maybe with none, and until then shown() is empty: history may
  // have been cleared while the agent wasn't running.
  void remove(const nlohmann::json &gone);
  bool forget(const std::string &site) const;
  bool any() const;
  // How a model sees them: the 10 visited on the most days, and the 10 latest.
  // Adds the sites it names to `sites`.
  std::string shown(std::vector<std::string> &sites) const;
};
