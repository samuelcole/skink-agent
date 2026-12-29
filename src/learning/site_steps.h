#pragma once
#include "memory/site_privacy.h"
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

// One turn's observations, in memory only. Names and addresses still need
// checks before anything is saved. What was typed is never part of a step.
struct SiteTrace {
  struct Entry {
    std::string origin, what; // "open", "click", "type", "press" or "tool"
    std::string path, query, title; // of a page that was opened
    std::string role, name, under, key;
    size_t after = 0; // number of completed steps when the page opened or was read
    std::string observed; // unmodified address for the in-memory disclosure check only
  };
  // What each page itself returned, before Skink adds a word. The newest go last.
  std::vector<std::pair<std::string, std::string>> pages; // origin and text
  void keepPage(const std::string &origin, const std::string &text);
  std::string generation; // captured before the first page action
  std::vector<Entry> steps;
  std::vector<Entry> reads; // origin, path and title
  // Compared in memory, never saved: the addresses the model asked for, before
  // any redirect, and what this turn typed, on which site and by which step.
  std::vector<std::string> wrote; // the person's own messages in this chat, whole
  std::vector<std::string> asked;
  struct Typed {
    std::string origin, text;
    size_t after = 0;
  };
  std::vector<Typed> typed;
  // A person did these steps by hand.
  bool browsed = false;
  // The words each site publishes itself, in its menus and its own guide. They
  // can only keep a word that's in an address already, never add one. Compared
  // in memory, never saved.
  std::map<std::string, std::set<std::u32string>> published;
  void publish(const std::string &origin, const std::string &text);
  // The kinds of page step whose last try didn't work. While there are any, the
  // task didn't end well, whatever the answer says.
  std::set<std::string> failed;
  // Only browser-supplied headers count, never a URL in the page body.
  void observe(const std::string &tool, const std::string &result);
  // A page that opened. Errors and bot checks aren't learned.
  void open(const std::string &url, const std::string &title, int status = 200);
  void act(const std::string &origin, const std::string &what,
           const std::string &role, const std::string &name,
           const std::string &under = "", const std::string &key = "",
           const std::string &text = "");
  void read(const std::string &url, const std::string &title = "");
  // One of the site's own tools ran. Its name only, never what it was given.
  void tool(const std::string &name);
};

// The site whose page a tool's result shows, by the browser's own word. Empty
// if the result doesn't say.
std::string resultSite(const std::string &tool, const std::string &result);

// What a trace teaches about one site, before anything personal is taken out:
// {sections, workflows}. Null if it teaches nothing.
// `own` is the words that belong to the person. They're left out, unless
// `guide`, what's saved for the site, already has them in the same place, or
// the site publishes them. One also stays in an address's first part and in
// the name of a button or a box. What stays only for that is marked "said": it
// isn't proof that it's the site's. addsTyped() then refuses what was typed.
nlohmann::json induce(const SiteTrace &trace, const std::string &origin,
                      const PersonalTerms &terms,
                      const std::set<std::u32string> &own = {},
                      const nlohmann::json &guide = nullptr);

// The one check of what was typed, just before saving. If what a task would add
// holds the whole of it anywhere, for whatever reason, none of it is saved. One
// ordinary word of a longer text may stay, as in goose. disclosesMemory() does
// the same for a memory, or a long part of one.
bool addsTyped(const nlohmann::json &added, const std::vector<std::string> &typed);

// Whether a text holds one of these words. A longer one counts inside another
// word too, as in /anamarlowe.
bool holdsOwnWord(const std::string &text, const std::set<std::u32string> &own);

// The words that a site's notes don't have already. What's in the notes came
// from a task where nobody said it, so it's the site's.
std::set<std::u32string> notInNotes(std::set<std::u32string> own, const nlohmann::json &guide);
