#include "search.h"
#include "agent/check.h"
#include "platform/text.h"
#include "tasks.h"
#include <algorithm>
#include <optional>
#include <set>
#include <vector>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMost = 20;
constexpr size_t kExcerptWords = 4;
constexpr size_t kExcerptLength = 40;

struct Word {
  size_t start, end; // in the text's code points
  u32string folded;
};

bool apostrophe(char32_t c) { return c == U'\'' || c == U'’' || c == U'‘'; }

// Accents written apart from their letter, and characters nobody sees: part
// of the word they're in.
bool joins(char32_t c) {
  return (c >= 0x300 && c <= 0x36f) || c == 0x3099 || c == 0x309a ||
         c == 0xad || (c >= 0x200b && c <= 0x200f) || c == 0x2060;
}

// Chinese and Japanese don't put spaces between words. Korean does, but
// joins endings and other nouns to them.
bool unspaced(char32_t c) { return c >= 0x2e80; }

u32string folded(u32string_view word) {
  u32string out;
  if (ranges::all_of(word, [](char32_t c) { return c < 0x80; })) {
    out = word;
    for (auto &c : out)
      c = lower(c);
  } else {
    out = foldText(utf8(word));
    ranges::replace_if(out, apostrophe, U'\'');
  }
  if (out.ends_with(U"'s"))
    out.resize(out.size() - 2);
  return out;
}

vector<Word> wordsOf(const u32string &text) {
  vector<Word> words;
  for (size_t i = 0; i < text.size();) {
    if (!isWord(text[i])) {
      ++i;
      continue;
    }
    const size_t start = i;
    const auto same = [&](size_t at) {
      return at < text.size() && isWord(text[at]) &&
             unspaced(text[at]) == unspaced(text[start]);
    };
    while (same(i) || (i < text.size() && (joins(text[i]) ||
                                           (apostrophe(text[i]) && same(i + 1)))))
      ++i;
    auto word = folded(u32string_view(text).substr(start, i - start));
    if (!word.empty())
      words.push_back({start, i, std::move(word)});
  }
  return words;
}

bool holds(const Word &word, const u32string &term) {
  return unspaced(term.front()) ? word.folded.find(term) != u32string::npos
                                : word.folded.starts_with(term);
}

// "what did skink say about marrow" looks for marrow.
set<u32string> termsOf(const string &query) {
  static const set<u32string> common = {
      U"a",    U"about", U"an",   U"and",  U"are",  U"at",   U"did",
      U"do",   U"does",  U"for",  U"from", U"how",  U"i",    U"in",
      U"is",   U"it",    U"me",   U"my",   U"of",   U"on",   U"or",
      U"said", U"say",   U"skink", U"tell", U"that", U"the", U"to",
      U"was",  U"what",  U"when", U"where", U"which", U"who", U"why",
      U"with", U"you"};
  set<u32string> all, telling;
  for (auto &word : wordsOf(codePoints(query))) {
    if (!common.contains(word.folded))
      telling.insert(word.folded);
    all.insert(std::move(word.folded));
  }
  return telling.empty() ? all : telling;
}

void strike(set<u32string> &terms, const vector<Word> &words) {
  erase_if(terms, [&](const auto &term) {
    return ranges::any_of(words,
                          [&](const auto &word) { return holds(word, term); });
  });
}

// From the word found, within its own line and without its Markdown.
string excerpt(const u32string &text, const vector<Word> &words, size_t at,
               const u32string &term) {
  auto start = words[at].start;
  if (unspaced(term.front()))
    // Folding can join letters, so count in the text as it was written.
    while (start + 1 < words[at].end &&
           foldText(utf8(u32string_view(text).substr(
                        words[at].start, start + 1 - words[at].start)))
                   .size() <= words[at].folded.find(term))
      ++start;
  auto end = words[at].end;
  for (size_t i = at + 1; i < words.size() && i < at + kExcerptWords; ++i) {
    if (words[i].end - start > kExcerptLength ||
        text.substr(end, words[i].start - end).find(U'\n') != u32string::npos)
      break;
    end = words[i].end;
  }
  u32string out;
  for (auto c : text.substr(start, min(end - start, kExcerptLength)))
    if (u32string_view(U"*_`#|").find(c) == u32string_view::npos)
      out += c;
  return utf8(out);
}

struct Said {
  string role;
  string text;
};

vector<Said> transcript(const string &root, const json &item) {
  vector<Said> said;
  if (!item.contains("sessionId"))
    return said;
  try {
    for (const auto &event :
         TaskLog::readEventsFor(root, item.at("sessionId"))) {
      auto type = eventField<string>(event, "type", "");
      if (type == "turn_start" &&
          (eventField<bool>(event, "handedBack", false) ||
           eventField<bool>(event, "looked", false)))
        continue; // a button, not their words
      if (type == "turn_start")
        said.push_back({"user", eventField<string>(event, "question", "")});
      else if (type == "text")
        said.push_back({"assistant", eventField<string>(event, "text", "")});
    }
  } catch (...) {
    // One log that can't be read never costs the rest of the search.
  }
  return said;
}

// Nothing if a word isn't there; otherwise the item, with its match.
optional<json> found(json item, const set<u32string> &terms,
                     const string &root) {
  auto unnamed = terms;
  for (auto key : {"text", "url"})
    strike(unnamed, wordsOf(codePoints(item.value(key, ""))));
  if (unnamed.empty())
    return item;
  auto missing = unnamed;
  size_t most = 0;
  for (const auto &[role, text] : transcript(root, item)) {
    const auto points = codePoints(text);
    const auto words = wordsOf(points);
    // Quoted from the message that holds the most of them.
    size_t held = 0, first = words.size();
    const u32string *quoted = nullptr;
    for (const auto &term : unnamed) {
      auto at = ranges::find_if(
          words, [&](const auto &word) { return holds(word, term); });
      if (at == words.end())
        continue;
      ++held;
      if (size_t i = at - words.begin(); i < first) {
        first = i;
        quoted = &term;
      }
    }
    if (held > most) {
      most = held;
      item["match"] = {{"role", role},
                       {"text", excerpt(points, words, first, *quoted)}};
    }
    strike(missing, words);
    if (missing.empty())
      return item;
  }
  return nullopt;
}
} // namespace

json findItems(const json &items, const string &query, const string &root) {
  require(query.size() <= 4096);
  const auto terms = termsOf(query);
  json matches = json::array();
  if (terms.empty())
    return matches;
  vector<json> newest(items.rbegin(), items.rend());
  ranges::stable_sort(newest, greater{}, [](const json &item) {
    return item.value("finished_at", "");
  });
  for (auto &item : newest) {
    if (auto match = found(std::move(item), terms, root))
      matches.push_back(std::move(*match));
    if (matches.size() == kMost)
      break;
  }
  return matches;
}
