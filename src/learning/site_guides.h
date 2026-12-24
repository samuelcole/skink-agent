#pragma once
#include "memory/site_privacy.h"
#include <filesystem>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Guides to sites: what kinds of page a site has, and steps that worked there,
// so a later visit doesn't rediscover them. Learned without a model from what
// ran in a turn. The second time a workflow works, the model may add one topic
// in prose.
//
// A guide is untrusted, whoever wrote it. It never grants anything, and the
// live page wins over it. It's about the site and never the person, for a
// general audience, so it's kept apart from memories, in the agent's own
// store, where every model can use it.
//
// Ported from goose's ui/desktop/src/acp: mapInduction.ts, agentMaps.ts and
// distill.ts (SKK-46, SKK-50, SKK-102, SKK-106, SKK-109). A guide's shape is
// the map's there, and a record's is skink-memory's AgentMapStore's, so either
// can move by copying.

// "https://example.org", or "https://example.org:8443". Empty for anything
// that isn't an ordinary web address.
std::string siteOrigin(const std::string &url);

// What happened on pages in one turn, or one stretch of the user's own
// browsing, in order.
struct SiteTrace {
  struct Entry {
    std::string origin, what; // "open", "click", "type" or "press"
    std::string path, query, title; // of a page that was opened
    std::string role, name, under, key;
  };
  std::vector<Entry> steps;
  std::vector<Entry> reads; // origin, path and title
  // A page that opened. Errors and bot checks aren't learned.
  void open(const std::string &url, const std::string &title, int status = 200);
  void act(const std::string &origin, const std::string &what,
           const std::string &role, const std::string &name,
           const std::string &under = "", const std::string &key = "");
  void read(const std::string &url, const std::string &title = "");
};

// An https site with a public name and the usual port. One on a home or office
// network has a guide for nobody else, and says something about its owner.
bool publicSite(const std::string &origin);

// Asks the model that answered whether its answer gave what was asked. That
// Skink pointed at something doesn't tell: it did in 11 of 14 runs that found
// nothing. This question was right for 49 of 51 answers with the small local
// model, in five languages, and never took a failure for a success (SKK-364).
// It can't tell that a confident answer is wrong.
std::string foundRequest(const std::string &question, const std::string &answer);
bool saysFound(const std::string &reply);

struct LearnedSite {
  std::string origin;
  // A workflow whose steps have now run at least twice, and that isn't settled:
  // the model hasn't said yet that it found what was asked, or written a topic.
  std::string repeated;
};

// What a trace teaches about one site, before anything personal is taken out:
// {sections, workflows}. Null if it teaches nothing.
nlohmann::json induce(const SiteTrace &trace, const std::string &origin,
                      const PersonalTerms &terms);

class SiteGuides {
  using json = nlohmann::json;
  std::filesystem::path folder;
  // Every change reads a file, changes it and replaces it. Two tasks may end
  // on one site at once.
  mutable std::mutex changing;
  json record(const std::string &origin) const;
  void save(const std::string &origin, const json &guide,
            const char *source) const;

public:
  void open(const std::string &root);
  std::filesystem::path file(const std::string &origin) const;
  // The current guide, or null.
  json read(const std::string &origin) const;
  // `mayKeep` is asked about each site's part first, with its text.
  std::vector<LearnedSite>
  learn(const SiteTrace &trace, const PersonalTerms &terms, bool browsed,
        const std::function<bool(const std::string &)> &mayKeep) const;
  // Where a site's own search is, from one the person made by hand. The browser
  // sends the site, the path and the name of the part of the address that held
  // the words, and never the words. Returns whether it was kept: anything but
  // a plain address is refused.
  bool keepSearch(const std::string &origin, const std::string &path,
                  const std::string &key) const;
  // A search address is dropped when it stops working: Skink opened `asked`,
  // and the site said there's no such page (`gone`), or it led to another site
  // or to the front page. A site can be down for a while (`landed` is empty),
  // and a shop may jump straight to its only match, so those count against it
  // only when they happen three times running. Never throws: it runs inside a
  // page tool.
  void checkSearch(const std::string &asked, const std::string &landed,
                   bool gone = false) const;
  // Removes everything kept about a site, earlier versions too.
  void forget(const std::string &origin) const;
  // The model's word on a repeated workflow. If it found what was asked, the
  // workflow and its pages are shown from now on, and this returns whether to
  // ask for a topic. If not, the run doesn't count.
  bool settle(const std::string &origin, const std::string &workflow,
              bool found) const;
  // What the model is asked once a workflow has worked twice.
  std::string topicRequest(const std::string &origin,
                           const std::string &workflow) const;
  // Takes the model's reply: one topic, or nothing. Returns why it wasn't
  // saved, or nothing. Either way the workflow isn't asked about again.
  std::string takeTopic(const std::string &origin, const std::string &workflow,
                        const std::string &reply,
                        const PersonalTerms &terms) const;
  // Kept while this is on trial, for the person judging it: what the model was
  // asked, and what it said.
  void note(const std::string &line) const;
  // The guide as a model sees it. Nothing if it says nothing: that a site has
  // pages, or that one is opened and then read, helps no one.
  std::string shown(const std::string &origin) const;
  // The site a message names by its address, if there's a guide for it.
  std::string named(const std::string &message) const;
};
