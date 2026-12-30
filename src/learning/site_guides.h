#pragma once
#include "site_steps.h"
#include <filesystem>
#include <functional>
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

bool supportedSearch(const std::string &pattern);
std::string normalizedTopicTitle(const std::string &line);

struct LearnedSite {
  std::string origin, repeated;
  std::string request; // what to ask the AI once, if the steps were repeated
  std::string workflow; // the steps from this visit, even on the first run
};

class SiteGuides {
  using json = nlohmann::json;
  std::filesystem::path folder;
  // Every change reads a file, changes it and replaces it, and tasks run side
  // by side.
  mutable std::mutex changing;
  std::function<bool()> mayWriteSteps;
  bool learns = true;
  json record(const std::string &origin) const;
  void save(const std::string &origin, const json &searches, const json &guide) const;
  // Learning waits for this agent's writers, then retries the folder lock
  // only briefly. The next message and quitting wait for it.
  bool learning(const std::function<void()> &change) const;
  void changeGuide(const std::string &origin, const std::function<void(json &)> &change,
                   bool keep = true) const;
  std::filesystem::path toolsFile(const std::string &origin) const;
  void saveTools(const std::string &origin, const json &tools) const;
  std::string stepHints(const std::string &origin) const;

public:
  void open(const std::string &root, std::function<bool()> mayWrite = {}, bool learning = true);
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
  bool searching(const std::string &url, bool steps = false) const;
  // Whether this is a page the site's guide names, exactly as it names it.
  bool names(const std::string &url) const;
  // Sites with notes, sorted by origin, 50 after the one named ("" for the
  // first page): {sites:[{origin, search, title?}], total, more}. Skip damaged or misfiled notes.
  json list(const std::string &after) const;
  // Forget invalidates in-flight visits across windows, without keeping
  // a list of sites the person removed.
  std::string generation() const;
  // Drop all the site's notes together.
  bool forget(const std::string &origin) const;
  // Drop every site's, damaged ones too, for when the person clears their
  // browsing data.
  void clear() const;
  // With keep off, it says what it would do and saves nothing.
  // Only for a turn that finished. The caller screens each candidate before
  // storage, without holding the store lock.
  using Check = std::function<bool(const std::string &)>;
  json read(const std::string &origin) const;
  std::vector<LearnedSite> learn(const SiteTrace &trace, const PersonalTerms &terms,
                                 const Check &mayKeep,
                                 const std::vector<std::string> &recalled = {},
                                 bool keep = true, bool mayTool = false) const;
  std::string topicRequest(const std::string &origin, const std::string &workflow) const;
  void finishWriting(const std::string &origin, const std::string &workflow,
                     const std::string &started, const std::string &newTool,
                     bool settle) const;
  std::string takeTopic(const std::string &origin, const std::string &workflow,
                        const std::string &reply, const PersonalTerms &terms,
                        const Check &mayKeep, const std::string &started = {},
                        const std::vector<std::string> &recalled = {}, bool checkOnly = false,
                        const std::string &newTool = {}) const;
  // One part of the guide, for a model that was shown only its name. Empty if
  // there's no such part.
  std::string topic(const std::string &origin, const std::string &name) const;
  std::string workflow(const std::string &origin, const std::string &id) const;
  // The tools Skink wrote for the site: see site_tools.h. Kept in a file of
  // their own beside its notes, and forgotten with them. Empty if there are
  // none, or the file is damaged.
  std::vector<std::string> toolOrigins() const;
  json tools(const std::string &origin) const;
  // Saves one, or mends the one with its name. `started` is generation() from
  // before the turn. Returns why not, worded for the AI, or nothing.
  std::string keepTool(const std::string &origin, const json &sent, const PersonalTerms &terms,
                       const Check &mayKeep, const std::string &started = {},
                       const std::vector<std::string> &recalled = {}, std::string *newTool = nullptr) const;
  // The same checks, saving nothing: what the AI can put right before it's kept.
  struct ToolCheck {
    std::string problem; // for the AI; may include words from the chat
    const char *reason = "tool-format"; // fixed diagnostic, never the problem text
  };
  ToolCheck checkTool(const std::string &origin, const json &sent, const PersonalTerms &terms,
                      const std::vector<std::string> &recalled = {}) const;
  // Counts how a run went, unless the tool was mended meanwhile. Never throws.
  void toolRan(const std::string &origin, const std::string &name, const std::string &revision,
               bool worked) const;
  // Step hints are separately gated from remembered searches, and so are the
  // tools Skink made: they're named only where they'd be offered.
  std::string shown(const std::string &origin, bool steps = false) const;
  // The site a message names by its address, if there's a guide for it.
  std::string named(const std::string &message, bool steps = false) const;
};
