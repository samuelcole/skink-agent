#pragma once
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

// Where a site's own search is, so that Skink can open the answer to a search
// instead of guessing an address. Learned from a search the person makes by
// hand: the browser sees where it leads, and tells the agent (skink/site-guides).
//
// A guide is about the site and never the person. The words searched for never
// come here. A guide is untrusted, whoever it came from: it grants nothing, and
// the live page wins over it. Every model can use it.

// "https://example.org", or "https://example.org:8443". Empty for anything
// that isn't an ordinary web address.
std::string siteOrigin(const std::string &url);

// An https site with a public name and the usual port. One on a home or office
// network has a guide for nobody else, and says something about its owner.
bool publicSite(const std::string &origin);

// Where webpane_open ended up, or nothing if the site answered with an error.
std::string openedPage(const std::string &result);
// Whether a site answered that it doesn't have the page that was opened.
bool noSuchPage(const std::string &result);

class SiteGuides {
  using json = nlohmann::json;
  std::filesystem::path folder;
  // Every change reads a file, changes it and replaces it, and tasks run side
  // by side.
  mutable std::mutex changing;
  void save(const std::string &origin, const json &searches) const;

public:
  void open(const std::string &root);
  std::filesystem::path file(const std::string &origin) const;
  // [{path, key, misses, checkedForOthers}], the newest last. Empty if there
  // are none, or the file is damaged.
  json searches(const std::string &origin) const;
  // The site, the path and the name of the part of the address that held the
  // words. Returns whether it was kept: anything but a plain address is refused.
  bool keepSearch(const std::string &origin, const std::string &path,
                  const std::string &key) const;
  // Drops a search that stopped working: Skink opened `asked`, and three times
  // running it failed (`landed` is empty) or led somewhere else. Once isn't
  // enough. A site can be down, ask for a sign-in, answer "not found" when
  // there are no results, or jump straight to the only one. Never throws: it
  // runs inside a page tool.
  void checkSearch(const std::string &asked, const std::string &landed) const;
  // Whether this address is one of the site's saved searches, whatever the words.
  bool searching(const std::string &url) const;
  // Sites with a saved search, sorted by origin, 50 after the one named (""
  // for the first page): {sites:[{origin}], total, more}. Reads each file
  // through searches(), so a damaged one or one copied under another site's
  // name is skipped, never fatal.
  json list(const std::string &after) const;
  // Whether a saved search was dropped. False for a bad origin or one with
  // none, same as today's forget.
  bool forget(const std::string &origin) const;
  // The guide as a model sees it, or nothing.
  std::string shown(const std::string &origin) const;
  // The site a message names by its address, if there's a guide for it.
  std::string named(const std::string &message) const;
};
