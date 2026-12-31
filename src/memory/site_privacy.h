#pragma once
#include <deque>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>

// What Skink keeps about a site holds how the site works, and nothing about
// the user. Everything saved about one passes through here, whoever wrote it.

// What the user wrote in one chat. Held in memory only, never saved.
struct PersonalTerms {
  std::set<std::u32string> said;
  std::deque<std::string> typed;
  std::set<std::u32string> typedWords; // every word of those, short and common ones too
  std::deque<std::string> chosen; // entries in a page's lists, and their groups
  // The user's own message.
  void hear(const std::string &message);
  // A value that went into a page's field.
  void type(const std::string &value);
  // An entry chosen in a page's list, or its group. Kept apart from what was
  // typed, since it's often an everyday word that a site's own names have too.
  void choose(const std::string &value);
};

// Whether a role is one that pages really use. These say nothing about anyone.
bool knownRole(const std::string &role);
// Whether a text is one of the blanks that the steps learned from a site leave,
// whole. Text a page wrote that only looks like one, as in "Select {Li}", isn't.
bool ourBlank(const std::string &text);

// The words of a text that could say something about the user.
std::set<std::u32string> wordsOf(const std::string &text);
// All of them, for what may never be saved.
std::set<std::u32string> everyWordOf(const std::string &text);

// Generalizes a site's map in place. Account numbers, email addresses and
// long ids go wherever they are, and so does anything the user typed. A word
// the user said goes where it lands below a site's top level, as in
// /search/site/<word>: a top-level path such as /events is how the site works.
//
// A client saves a whole map each time. Entries that are already in stored,
// the site's current map, keep the words this chat's user happened to say, and
// any single word they typed, or every chat would wear away what others
// learned. Everything else still goes.
void generalizeMap(nlohmann::json &map, const PersonalTerms &terms,
                   const nlohmann::json &stored = nullptr);

// A record that can't be saved because it holds personal details.
struct PersonalRecord : std::runtime_error {
  PersonalRecord() : std::runtime_error("The record holds personal details") {}
};

// Whether a saved tool holds an email address or something the user typed or
// chose. Its
// code can't be generalized without breaking it, so it isn't kept.
bool holdsPersonal(const nlohmann::json &value, const PersonalTerms &terms);
