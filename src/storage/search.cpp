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

bool apostrophe(char32_t c) { return c == U'\'' || c == U'’'; }

vector<Word> wordsOf(const u32string &text) {
  vector<Word> words;
  for (size_t i = 0; i < text.size();) {
    if (!isWord(text[i])) {
      ++i;
      continue;
    }
    size_t start = i;
    while (i < text.size() &&
           (isWord(text[i]) || (apostrophe(text[i]) && i + 1 < text.size() &&
                                isWord(text[i + 1]))))
      ++i;
    auto folded = foldText(utf8(u32string_view(text).substr(start, i - start)));
    ranges::replace(folded, U'’', U'\'');
    if (folded.ends_with(U"'s"))
      folded.resize(folded.size() - 2);
    if (!folded.empty())
      words.push_back({start, i, std::move(folded)});
  }
  return words;
}

// Chinese and Japanese don't put spaces between words.
bool unspaced(char32_t c) { return c >= 0x2e80; }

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
string excerpt(const u32string &text, const vector<Word> &words, size_t at) {
  const auto start = words[at].start;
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
  for (const auto &[role, text] : transcript(root, item)) {
    const auto points = codePoints(text);
    const auto words = wordsOf(points);
    for (size_t i = 0; i < words.size() && !item.contains("match"); ++i)
      if (ranges::any_of(unnamed,
                         [&](const auto &term) { return holds(words[i], term); }))
        item["match"] = {{"role", role}, {"text", excerpt(points, words, i)}};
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
