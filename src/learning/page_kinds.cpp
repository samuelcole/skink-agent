#include "page_kinds.h"
#include "platform/text.h"
#include <algorithm>
#include <optional>
#include <regex>
#include <vector>
using namespace std;

namespace {
vector<string> segmentsOf(const string &path) {
  vector<string> parts{""};
  for (const char c : path)
    if (c == '/')
      parts.emplace_back();
    else
      parts.back() += c;
  return parts;
}

bool placeholder(const string &segment) {
  static const regex form(R"(\{[\w -]+\})");
  return segment.size() < 60 && regex_match(segment, form);
}

// An id rather than a word: all digits, four or more digits in a row, a long
// hex id, or a long mix with digits in two or more places, as in
// "ab12cd34ef". "season2", "orders2" and "episode10" are words.
bool numbered(const string &encoded) {
  // "Caf%C3%A9" is a word: its escapes' digits aren't the address's.
  const string segment = percentDecoded(encoded);
  size_t digits = 0, runs = 0, run = 0, longest = 0;
  bool hex = true;
  for (const unsigned char c : segment) {
    hex = hex && isxdigit(c);
    if (isdigit(c)) {
      ++digits;
      runs += !run++;
      longest = max(longest, run);
    } else {
      run = 0;
    }
  }
  return (digits && digits == segment.size()) || longest >= 4 ||
         (hex && digits && segment.size() >= 12) ||
         (codePoints(segment).size() >= 8 && runs >= 2);
}

// Lowercase, with one space for each run of spaces, "-", "_" or "+".
u32string plainWords(const string &text) {
  u32string out;
  for (const char32_t c : lower(codePoints(percentDecoded(text)))) {
    const bool gap = isSpace(c) || c == U'-' || c == U'_' || c == U'+';
    if (!gap)
      out += c;
    else if (!out.empty() && out.back() != U' ')
      out += U' ';
  }
  while (!out.empty() && out.back() == U' ')
    out.pop_back();
  return out;
}

// "Firefox - Wikipedia": the title's first part, before the site's name.
optional<u32string> titleSubject(const string &title) {
  const auto text = codePoints(title);
  for (size_t i = 1; i + 1 < text.size(); ++i)
    if (u32string_view(U"-–—|·:").find(text[i]) != u32string_view::npos &&
        isSpace(text[i - 1]) && isSpace(text[i + 1])) {
      auto subject = plainWords(utf8(text.substr(0, i)));
      return subject.empty() ? nullopt : optional(std::move(subject));
    }
  return {};
}

// How the title was written in the address, from one example of it.
string blankFor(const string &segment, const string &title) {
  const string written = percentDecoded(segment);
  string out = "the page's title";
  const auto capital = [](const string &s) {
    return any_of(s.begin(), s.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
  };
  if (capital(title.substr(0, segment.size())) && !capital(written))
    out += " in lowercase";
  // Only a gap between words shows what stands for a space. "Berners-Lee"
  // has a dash of its own.
  if (written.find('_') != string::npos)
    out += ", with underscores for spaces";
  else if (written.find('+') != string::npos)
    out += ", with plus signs for spaces";
  else if (written.find('-') != string::npos &&
           title.find(written) == string::npos)
    out += ", with dashes for spaces";
  return out;
}

string humanize(const string &segment) {
  string words = percentDecoded(segment);
  replace_if(words.begin(), words.end(), [](char c) { return c == '-' || c == '_'; }, ' ');
  if (!words.empty() && words[0] >= 'a' && words[0] <= 'z')
    words[0] = static_cast<char>(words[0] - 'a' + 'A');
  return words;
}

string joined(const vector<string> &words) {
  string out;
  for (const auto &word : words)
    out += (out.empty() ? "" : " › ") + word;
  return out;
}
} // namespace

PageKind pageKind(const string &origin, const string &path, const string &title,
                  bool signedIn, const function<bool(const string &)> &siteWords) {
  const auto raw = segmentsOf(path);
  const auto lowerTitle = lower(codePoints(title));
  const auto subject = titleSubject(title);
  // A part below the first that spells out what the title says the page is
  // about names one page of a kind, as an article's name does under /wiki.
  // The first part is the site's own section ("/news", "News | The Site").
  const auto namesSubject = [&](size_t i) {
    return i >= 2 && subject && plainWords(raw[i]) == *subject;
  };
  const auto pairInTitle = [&](const string &a, const string &b) {
    return !a.empty() && !b.empty() &&
           lowerTitle.find(lower(codePoints(a + "/" + b))) != u32string::npos;
  };
  const auto namedInTitle = [&](size_t i) {
    return (i && pairInTitle(raw[i - 1], raw[i])) ||
           (i + 1 < raw.size() && pairInTitle(raw[i], raw[i + 1]));
  };
  const auto plain = [](const string &s) {
    return all_of(s.begin(), s.end(), [](char c) { return c >= 'a' && c <= 'z'; });
  };
  auto parts = raw;
  PageKind kind;
  for (size_t i = 0; i < parts.size(); ++i) {
    auto &part = parts[i];
    if (part.empty())
      continue;
    // Before the digits, and before the site's own words: a site like
    // Wikipedia links to nearly every article, so each name is one of those.
    if (namesSubject(i)) {
      kind.blank = blankFor(part, title);
      part = "{name}";
    } else if (part == "{id}" || numbered(part))
      part = "{n}";
    else if (placeholder(part))
      part = signedIn && part == "{value}" ? "{name}" : part;
    else if (signedIn && !siteWords(part) && (!plain(part) || namedInTitle(i)))
      part = "{name}";
  }
  vector<string> words;
  string trailing;
  for (size_t i = 0; i < parts.size(); ++i) {
    kind.path += (i ? "/" : "") + parts[i];
    if (placeholder(parts[i])) {
      kind.pattern = true;
      if (trailing.empty())
        trailing = parts[i];
    } else if (!parts[i].empty()) {
      words.push_back(humanize(parts[i]));
      trailing.clear();
    }
  }
  if (!kind.pattern) {
    kind.title = title;
  } else if (words.empty()) {
    string host = origin.substr(origin.find("://") + 3);
    if (host.starts_with("www."))
      host.erase(0, 4);
    kind.title = host + " page";
  } else {
    if (!trailing.empty())
      words.push_back(trailing);
    kind.title = joined(words);
  }
  return kind;
}

string titleFromPath(const string &path) {
  vector<string> words;
  for (const auto &part : segmentsOf(path))
    if (!part.empty())
      words.push_back(humanize(part));
  return words.empty() ? "Home" : joined(words);
}
