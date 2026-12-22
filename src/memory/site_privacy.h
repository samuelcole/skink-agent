#pragma once
#include <deque>
#include <nlohmann/json.hpp>
#include <set>
#include <string>

// What Skink keeps about a site holds how the site works, and nothing about
// the user. Everything saved about one passes through here, whoever wrote it.

// What the user wrote in one chat. Held in memory only, never saved.
struct PersonalTerms {
  std::set<std::u32string> said;
  std::deque<std::string> typed;
  // The user's own message.
  void hear(const std::string &message);
  // A value that went into a page's field.
  void type(const std::string &value);
};

// The words of a text that could say something about the user.
std::set<std::u32string> wordsOf(const std::string &text);

// Generalizes a site's map in place. Account numbers, email addresses and
// long ids go wherever they are, and so does anything the user typed. A word
// the user said goes where it lands below a site's top level, as in
// /search/site/<word>: a top-level path such as /events is how the site works.
//
// A client saves a whole map each time. Entries that are already in stored,
// the site's current map, passed through here when they were learned. They
// stay as they are, or every chat would wear away what others learned.
void generalizeMap(nlohmann::json &map, const PersonalTerms &terms,
                   const nlohmann::json &stored = nullptr);

// Whether a saved tool holds an email address or something the user typed. Its
// code can't be generalized without breaking it, so it isn't kept.
bool holdsPersonal(const nlohmann::json &value, const PersonalTerms &terms);
