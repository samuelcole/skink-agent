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
  std::set<std::u32string> numbers; // the numbers in what was said or typed: see numbersIn()
  std::string boxes; // the last values typed one after another with no letters in them
  // The user's own message.
  void hear(const std::string &message);
  // A value that went into a page's field.
  void type(const std::string &value);
};

// The words of a text that could say something about the user.
std::set<std::u32string> wordsOf(const std::string &text);
// All of them, for what may never be saved.
std::set<std::u32string> everyWordOf(const std::string &text);

// The numbers of four digits or more in a text, without the spaces and
// punctuation inside them: 4111 1111 1111 1111, +1 (415) 555-0132, 1984-03-07.
// Which digits belong together isn't known, so each run of neighbors counts.
std::set<std::u32string> numbersIn(const std::string &text);
// Whether a text holds one of them, however it's spaced or punctuated there.
bool holdsNumber(const std::string &text, const std::set<std::u32string> &numbers);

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

// Whether a saved tool holds an email address or something the user typed. Its
// code can't be generalized without breaking it, so it isn't kept.
bool holdsPersonal(const nlohmann::json &value, const PersonalTerms &terms);
