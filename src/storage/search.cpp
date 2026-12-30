#include "search.h"
#include "items.h"
#include "agent/check.h"
#include "platform/text.h"
#include "tasks.h"
#include "tools/passage.h"
#include <algorithm>
#include <chrono>
#include <optional>
#include <set>
#include <vector>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMost = 20;
constexpr size_t kExcerptWords = 4;
constexpr size_t kExcerptLength = 40;
// For a model, which gets more to choose by.
constexpr size_t kMostTasks = 5, kSaidBefore = 80, kSaidAfter = 220;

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

static vector<json> lastFinishedFirst(const json &items) {
  vector<json> newest(items.rbegin(), items.rend());
  ranges::stable_sort(newest, greater{}, [](const json &item) {
    return item.value("finished_at", "");
  });
  return newest;
}

json findItems(const json &items, const string &query, const string &root) {
  require(query.size() <= 4096);
  const auto terms = termsOf(query);
  json matches = json::array();
  if (terms.empty())
    return matches;
  for (auto &item : lastFinishedFirst(items)) {
    if (auto match = found(std::move(item), terms, root))
      matches.push_back(std::move(*match));
    if (matches.size() == kMost)
      break;
  }
  return matches;
}

json searchTasks(const json &items, const string &query, const string &root,
                 const Items &list, const atomic_bool &stop) {
  const auto terms = termsOf(query.substr(0, 4096));
  vector<pair<size_t, json>> ranked;
  const auto rank = [&](json &item, const vector<Said> &lines) {
    auto missing = terms;
    for (auto key : {"text", "url"})
      strike(missing, wordsOf(codePoints(item.value(key, ""))));
    size_t most = 0;
    for (const auto &[role, text] : lines) {
      const auto points = codePoints(text);
      const auto words = wordsOf(points);
      auto here = terms;
      strike(here, words);
      strike(missing, words);
      if (terms.size() - here.size() <= most)
        continue;
      most = terms.size() - here.size();
      const auto at = ranges::find_if(words, [&](const auto &word) {
        return ranges::any_of(
            terms, [&](const auto &term) { return holds(word, term); });
      });
      const size_t from = at->start > kSaidBefore ? at->start - kSaidBefore : 0;
      item["said"] = string(role == "user" ? "User: " : "Skink: ") +
                     utf8(u32string_view(points).substr(
                         from, at->start - from + kSaidAfter));
    }
    const size_t held = terms.size() - missing.size();
    if (held || terms.empty())
      ranked.emplace_back(held, std::move(item));
  };

  // Refresh membership once per short batch, not once per log. The caller
  // already selected the chats this turn may read; never add a new one.
  const auto key = [](const json &item) {
    return pair{item.at("identifier").get<string>(), item.value("sessionId", "")};
  };
  const auto current = [&] {
    set<pair<string, string>> chats;
    for (const auto &item : list.list(true))
      chats.insert(key(item));
    return chats;
  };
  auto tasks = lastFinishedFirst(items);
  auto next = tasks.begin();
  while (next != tasks.end()) {
    vector<pair<json, vector<Said>>> batch;
    list.readForTurn(stop, [&] {
      const auto chats = current();
      const auto until = chrono::steady_clock::now() + chrono::milliseconds(20);
      do {
        auto &item = *next++;
        if (chats.contains(key(item))) {
          auto lines = terms.empty() ? vector<Said>{} : transcript(root, item);
          batch.emplace_back(std::move(item), std::move(lines));
        }
      } while (next != tasks.end() && !stop && chrono::steady_clock::now() < until);
    });
    for (auto &[item, lines] : batch) {
      require(!stop);
      rank(item, lines);
    }
  }
  ranges::stable_sort(ranked, greater{}, [](const auto &one) { return one.first; });
  json best = json::array();
  list.readForTurn(stop, [&] {
    // A removal may have finished while earlier hits were being ranked.
    const auto chats = current();
    for (auto &[held, item] : ranked) {
      if (best.size() == kMostTasks)
        break;
      if (chats.contains(key(item)))
        best.push_back(std::move(item));
    }
  });
  return best;
}

SaidTo saidTo(const string &provider, const string &root, const json &item) {
  bool said = false, unknown = false;
  bool open = false; // the latest turn hasn't said where it went
  try {
    for (const auto &event : TaskLog::readEventsFor(root, item.at("sessionId"))) {
      const auto type = eventField<string>(event, "type", "");
      if (type == "turn_start" || (type == "sent" && open)) {
        const auto to = eventField<string>(event, "provider", "");
        if (type == "turn_start") {
          unknown |= open; // the one before never did
          open = to.empty();
          said = true;
          if (open)
            continue;
        }
        open = false;
        // The same gateway under another account: signing in again can give the
        // same person a new one, so that isn't known to be another AI.
        const auto gateway = [](const string &who) {
          return who.substr(0, who.find('/'));
        };
        if (!to.empty() && gateway(to) != gateway(provider))
          return SaidTo::Another;
        unknown |= to != provider;
      }
    }
    unknown |= open;
  } catch (...) {
    return SaidTo::Unknown;
  }
  return said && !unknown ? SaidTo::Same : SaidTo::Unknown;
}

string taskTranscript(const string &root, const json &item) {
  string out;
  bool answering = false; // the answer is logged in parts
  const auto line = [&](const string &text) {
    if (!out.empty())
      out += "\n\n";
    out += text;
  };
  if (!item.contains("sessionId"))
    return out;
  try {
    for (const auto &event : TaskLog::readEventsFor(root, item.at("sessionId"))) {
      const auto type = eventField<string>(event, "type", "");
      if (type == "turn_start") {
        answering = false;
        const auto question = eventField<string>(event, "question", "");
        if (!question.empty() && !eventField<bool>(event, "handedBack", false))
          line("User: " + question);
      } else if (type == "text") {
        const auto text = eventField<string>(event, "text", "");
        if (answering)
          out += text;
        else
          line("Skink: " + text);
        answering = true;
      } else if (type == "tool_status" && event.contains("passage")) {
        if (const auto kept = passage::sanitize(event.at("passage"))) {
          const auto url = kept->value("url", "");
          line("Passage pointed at" + (url.empty() ? "" : " on " + url) + ": \"" +
               kept->value("text", "") + "\"");
          answering = false;
        }
      }
    }
  } catch (...) {
    return {};
  }
  return out;
}
