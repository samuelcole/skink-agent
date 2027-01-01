#include "site_privacy.h"
#include <map>
#include "platform/text.h"
#include <algorithm>
#include <functional>
#include <optional>
#include <vector>
using namespace std;
using json = nlohmann::json;
using Text = u32string;
using View = u32string_view;

bool knownRole(const string &role) {
  static const set<string> roles{
      "article", "button", "cell", "checkbox", "columnheader", "combobox", "gridcell", "heading", "img", "input",
      "link", "listbox", "listitem", "menuitem", "menuitemcheckbox", "menuitemradio", "option", "radio", "row",
      "rowheader", "searchbox", "select", "slider", "spinbutton", "summary", "switch", "tab", "textarea", "textbox",
      "treeitem"};
  return roles.contains(role);
}

bool ourBlank(const string &text) {
  static const set<string> blanks{"{n}", "{name}", "{words}", "{text}", "{heading}", "{tool}", "{item}"};
  return blanks.contains(text) ||
         (text.size() > 2 && text.front() == '{' && text.back() == '}' && knownRole(text.substr(1, text.size() - 2)));
}

namespace {
constexpr size_t mostSaid = 5000, mostTyped = 500;

bool digit(char32_t c) { return c >= '0' && c <= '9'; }
bool letter(char32_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool hex(char32_t c) {
  return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
bool any(View text, bool (*test)(char32_t)) {
  return any_of(text.begin(), text.end(), test);
}
bool all(View text, bool (*test)(char32_t)) {
  return all_of(text.begin(), text.end(), test);
}
bool among(char32_t c, View set) { return set.find(c) != View::npos; }

// The words and the gaps between them, in order.
void eachRun(View text, const function<void(View, bool)> &use) {
  for (size_t i = 0; i < text.size();) {
    const bool word = isWord(text[i]);
    size_t end = i + 1;
    while (end < text.size() && isWord(text[end]) == word)
      ++end;
    use(text.substr(i, end - i), word);
    i = end;
  }
}

vector<Text> split(View text, char32_t by) {
  vector<Text> parts;
  size_t start = 0;
  for (size_t i = 0; i <= text.size(); ++i)
    if (i == text.size() || text[i] == by) {
      parts.emplace_back(text.substr(start, i - start));
      start = i + 1;
    }
  return parts;
}

bool longNumber(View text) {
  size_t run = 0;
  for (const char32_t c : text)
    if ((run = digit(c) ? run + 1 : 0) >= 4)
      return true;
  return false;
}

// {id}, or {anything named like this}.
bool placeholder(View text) {
  return text.size() > 2 && text.front() == '{' && text.back() == '}' &&
         all(text.substr(1, text.size() - 2), [](char32_t c) {
           return digit(c) || letter(c) || c == '_' || c == ' ' || c == '-';
         });
}
bool placeholderSegment(View text) {
  return placeholder(text) || text.starts_with(U"*") ||
         (text.size() > 1 && text.front() == ':' &&
          all(text.substr(1), [](char32_t c) {
            return digit(c) || letter(c) || c == '_';
          }));
}

bool looksLikeId(View text) {
  if (text.find(U'@') != View::npos || longNumber(text))
    return true;
  if (text.size() >= 14 && text[8] == '-' && text[13] == '-' &&
      all(text.substr(0, 8), hex) && all(text.substr(9, 4), hex))
    return true;
  if (text.size() >= 12 && all(text, hex))
    return true;
  return text.size() >= 20 && any(text, digit) && any(text, letter) &&
         text.find(U'-') == View::npos;
}

// What a value looks like in an address: "Size 11 wide" is size-11-wide.
Text slug(View text) {
  Text out;
  eachRun(text, [&](View run, bool word) {
    out += word ? lower(Text(run)) : Text(U"-");
  });
  return out;
}

Text decoded(View segment) {
  return codePoints(percentDecoded(utf8(segment)));
}

Text withoutEmails(View text) {
  const auto local = [](char32_t c) {
    return !isSpace(c) && c != '/' && c != '@';
  };
  Text out;
  size_t from = 0;
  for (size_t at = text.find(U'@'); at != View::npos;
       at = text.find(U'@', at + 1)) {
    if (at < from)
      continue;
    size_t start = at, run = at + 1, end = 0;
    while (start > from && local(text[start - 1]))
      --start;
    while (run < text.size() && local(text[run]))
      ++run;
    for (size_t dot = run; !end && dot-- > at + 2;)
      if (text[dot] == '.') {
        size_t stop = dot + 1;
        while (stop < run && letter(text[stop]))
          ++stop;
        if (stop - dot > 2)
          end = stop;
      }
    if (start == at || !end)
      continue;
    out += text.substr(from, start - from);
    out += U"{email}";
    from = end;
  }
  return out.append(text.substr(from));
}

// Whether text has value at this place. A name such as Val or Mai is also part
// of {value} or {email}, so it only counts as a whole word.
bool hasAt(View text, size_t at, View value) {
  if (!text.substr(at).starts_with(value))
    return false;
  if (View(U"value").find(value) == View::npos &&
      View(U"email").find(value) == View::npos)
    return true;
  const auto end = at + value.size();
  return (!at || !isWord(text[at - 1])) &&
         (end == text.size() || !isWord(text[end]));
}

// Replaces every occurrence of any value, in any case, the longest first.
Text without(Text text, const vector<Text> &values, View by) {
  if (values.empty())
    return text;
  const Text folded = lower(text);
  Text out;
  for (size_t i = 0; i < text.size();) {
    const auto hit = find_if(values.begin(), values.end(), [&](const Text &v) {
      return hasAt(folded, i, v);
    });
    if (hit == values.end()) {
      out += text[i++];
    } else {
      out += by;
      i += hit->size();
    }
  }
  return out;
}

// The same, but whole words only: typing "sea" mustn't match "search".
Text withoutWhole(View text, const deque<string> &values) {
  Text out(text);
  vector<Text> longest;
  for (const auto &value : values)
    longest.push_back(lower(codePoints(value)));
  stable_sort(longest.begin(), longest.end(),
              [](auto &a, auto &b) { return a.size() > b.size(); });
  for (const auto &wanted : longest) {
    const auto folded = lower(out);
    Text next;
    size_t from = 0;
    for (auto at = folded.find(wanted); at != Text::npos;
         at = folded.find(wanted, at + 1)) {
      const auto end = at + wanted.size();
      if (at < from || (at && isWord(folded[at - 1])) ||
          (end < folded.size() && isWord(folded[end])))
        continue;
      next += View(out).substr(from, at - from);
      next += U"{value}";
      from = end;
    }
    if (from)
      out = next.append(View(out).substr(from));
  }
  return out;
}

// Some languages write no space between words.
bool unspaced(View text) {
  return any_of(text.begin(), text.end(), [](char32_t c) { return c >= 0x0E00; });
}

// What was chosen in a list is often an everyday word, so a short one counts
// only as a whole word: "Men" isn't in "Women". A longer one counts anywhere, as
// in "Portugal's", and so does one in a language without spaces.
bool wholeOnly(View chosen) { return chosen.size() < 5 && !unspaced(chosen); }

// Replaces those, the longest first. An entry can also be called "Name" or
// "Button", and the blanks that are already here stay whole.
Text withoutChosen(View text, const deque<string> &values) {
  vector<Text> longest;
  for (const auto &value : values)
    longest.push_back(lower(codePoints(value)));
  stable_sort(longest.begin(), longest.end(),
              [](auto &a, auto &b) { return a.size() > b.size(); });
  const auto folded = lower(Text(text));
  Text out;
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '{')
      if (const auto end = text.find(U'}', i); end != View::npos) {
        const auto name = utf8(text.substr(i, end + 1 - i));
        if (ourBlank(name) || name == "{value}" || name == "{email}" || name == "{id}") {
          out += text.substr(i, end + 1 - i);
          i = end + 1;
          continue;
        }
      }
    const auto hit = find_if(longest.begin(), longest.end(), [&](const Text &v) {
      const auto end = i + v.size();
      return View(folded).substr(i).starts_with(v) &&
             (!wholeOnly(v) || ((!i || !isWord(folded[i - 1])) && (end == folded.size() || !isWord(folded[end]))));
    });
    if (hit == longest.end()) {
      out += text[i++];
    } else {
      out += U"{value}";
      i += hit->size();
    }
  }
  return out;
}

// Stricter than withoutEmails, which only costs a map some detail. Code is
// full of "@": JSON-LD's '@type', XPath's @class, CSS's @media.
bool holdsEmail(View text) {
  const auto plain = [](char32_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
  };
  const auto ascii = [](char32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  for (auto at = text.find(U'@'); at != View::npos; at = text.find(U'@', at + 1)) {
    if (!at || !(plain(text[at - 1]) || among(text[at - 1], U"_%+")))
      continue;
    for (size_t i = at + 2; i + 2 < text.size() && plain(text[i - 1]); ++i)
      if (text[i] == '.' && ascii(text[i + 1]) && ascii(text[i + 2]))
        return true;
  }
  return false;
}

struct Generalizer {
  const PersonalTerms &terms;
  vector<Text> typed, typedSlugs, typedShort, typedMarks, ids;
  set<Text> words;

  explicit Generalizer(const PersonalTerms &terms) : terms(terms) {
    for (const auto &value : terms.typed) {
      auto text = lower(codePoints(value));
      const auto name = slug(text);
      if (count_if(name.begin(), name.end(), isWord) >= 3)
        typedSlugs.push_back(name);
      else { // "C++" is mostly marks, which a slug loses
        typedMarks.push_back(text);
        // "J D" is j-d and "#42" is 42, but only as words of their own.
        const auto from = find_if(name.begin(), name.end(), isWord);
        const auto to = find_if(name.rbegin(), name.rend(), isWord).base();
        if (to - from > 1)
          typedShort.emplace_back(from, to);
      }
      typed.push_back(std::move(text));
    }
    longestFirst(typed);
    for (const auto &value : terms.chosen) { // in an address
      const auto text = lower(codePoints(value)), name = slug(text);
      const auto from = find_if(name.begin(), name.end(), isWord);
      const auto to = find_if(name.rbegin(), name.rend(), isWord).base();
      if (unspaced(text) || to - from < 2)
        typedMarks.push_back(text);
      else if (wholeOnly(text) || count_if(name.begin(), name.end(), isWord) < 3)
        typedShort.emplace_back(from, to);
      else
        typedSlugs.push_back(name);
    }
  }
  static void longestFirst(vector<Text> &values) {
    stable_sort(values.begin(), values.end(),
                [](auto &a, auto &b) { return a.size() > b.size(); });
  }
  bool holdsTyped(View text) const {
    const auto plain = lower(Text(text));
    if (any_of(typedMarks.begin(), typedMarks.end(), [&](const Text &t) { return plain.find(t) != Text::npos; }))
      return true;
    const auto name = slug(text);
    if (any_of(typedShort.begin(), typedShort.end(), [&](const Text &t) { return (U"-" + name + U"-").find(U"-" + t + U"-") != Text::npos; }))
      return true;
    return any_of(typedSlugs.begin(), typedSlugs.end(), [&](const Text &t) {
      for (auto at = name.find(t); at != Text::npos; at = name.find(t, at + 1))
        if (hasAt(name, at, t))
          return true;
      return false;
    });
  }
  vector<Text> saidIn(View text) const {
    vector<Text> hits;
    for (const auto &word : wordsOf(utf8(text)))
      if (terms.said.contains(word))
        hits.push_back(word);
    return hits;
  }

  Text path(View value) {
    auto parts = split(value, U'/');
    Text out;
    for (size_t i = 0; i < parts.size(); ++i) {
      auto &part = parts[i];
      if (i)
        out += U'/';
      if (!part.empty() && !placeholderSegment(part)) {
        const auto plain = decoded(part);
        if (looksLikeId(part) || looksLikeId(plain)) {
          ids.push_back(lower(part));
          part = U"{id}";
        } else if (holdsTyped(plain)) {
          part = U"{value}";
        } else if (i >= 2) {
          const auto hits = saidIn(plain);
          words.insert(hits.begin(), hits.end());
          if (!hits.empty())
            part = U"{value}";
        }
      }
      out += part;
    }
    return out;
  }

  // Everything after an address's path. A fragment goes, and so does each
  // value, unless keepPlain and it says nothing about the user.
  Text query(View tail, bool keepPlain) {
    tail = tail.substr(0, tail.find(U'#'));
    if (!tail.starts_with(U"?"))
      return {};
    Text out;
    for (const auto &param : split(tail.substr(1), U'&')) {
      if (param.empty())
        continue;
      const auto equals = param.find(U'=');
      const auto name = equals == Text::npos ? Text() : param.substr(0, equals);
      const auto value =
          equals == Text::npos ? View(param) : View(param).substr(equals + 1);
      const auto plain = decoded(value);
      const bool keep = placeholder(value) ||
                        (keepPlain && !looksLikeId(plain) &&
                         !holdsTyped(plain) && saidIn(plain).empty());
      out += out.empty() ? U'?' : U'&';
      if (equals != Text::npos) {
        const auto plainName = decoded(name);
        out += looksLikeId(plainName) || holdsTyped(plainName) ? U"{value}" : name;
        out += U'=';
      }
      out += keep ? Text(value) : Text(U"{value}");
    }
    return out;
  }

  // A path or a whole address in a field of its own.
  Text address(View value) {
    size_t start = 0;
    if (const auto scheme = value.find(U"://"); scheme != View::npos)
      start = min(value.find(U'/', scheme + 3), value.size());
    const auto end = min(value.find_first_of(U"?#", start), value.size());
    return Text(value.substr(0, start)) + path(value.substr(start, end - start)) +
           query(value.substr(end), true);
  }

  // Each address in prose: with a scheme, a bare host such as
  // shop.example/path, or a path on its own.
  Text prose(View text) {
    const auto delimiter = [](char32_t c) {
      return isSpace(c) || among(c, U"()<>\"'?#");
    };
    Text out;
    for (size_t i = 0; i < text.size();) {
      const char32_t before = i ? text[i - 1] : U' ';
      size_t host = i;
      if (text.substr(i).starts_with(U"https://") ||
          text.substr(i).starts_with(U"http://")) {
        host = text.find(U"//", i) + 2;
        const auto start = host;
        while (host < text.size() && !delimiter(text[host]) && text[host] != '/')
          ++host;
        if (host == start)
          host = i;
      } else if (isWord(text[i]) && !isWord(before) && !among(before, U".@-")) {
        size_t end = i, dot = 0;
        while (end < text.size() && (isWord(text[end]) || among(text[end], U".-"))) {
          if (text[end] == '.')
            dot = end;
          ++end;
        }
        if (dot && end - dot > 2 && end < text.size() && text[end] == '/')
          host = end;
      }
      const bool bare = host == i && text[i] == '/' && !isWord(before) &&
                        before != '/' && before != ':';
      if (host == i && !bare) {
        out += text[i++];
        continue;
      }
      out += text.substr(i, host - i);
      size_t end = host;
      while (end < text.size() && !delimiter(text[end]))
        ++end;
      size_t stop = end;
      while (stop > host && among(text[stop - 1], U".,;:!"))
        --stop;
      out += path(text.substr(host, stop - host));
      out += text.substr(stop, end - stop);
      if (end < text.size() && (text[end] == '?' || text[end] == '#')) {
        size_t tail = end;
        while (tail < text.size() && !isSpace(text[tail]) &&
               !among(text[tail], U"()<>\"'"))
          ++tail;
        stop = tail;
        while (stop > end && among(text[stop - 1], U".,;:!"))
          --stop;
        out += query(text.substr(end, stop - end), false);
        out += text.substr(stop, tail - stop);
        end = tail;
      }
      i = end;
    }
    return out;
  }

  // Names, titles and prose. Call once every address has been seen, so that
  // an id found in one is known everywhere.
  Text plain(View value) const {
    Text out;
    eachRun(without(withoutEmails(value), ids, U"{id}"),
            [&](View run, bool word) {
              out += word && longNumber(run) ? View(U"{id}") : run;
            });
    const auto text = withoutChosen(without(std::move(out), typed, U"{value}"), terms.chosen);
    out.clear();
    eachRun(text, [&](View run, bool word) {
      const bool inBraces = !out.empty() && out.back() == '{';
      if (!word || inBraces)
        out += run;
      else if (words.contains(lower(Text(run))))
        out += U"{value}";
      else
        out += run;
    });
    return out;
  }
};

// "{value} of the {value} - Wikipedia" says nothing before the dash. Keeps
// only the parts of a title that still do.
optional<Text> readablePart(View title) {
  if (title.find(U'{') == View::npos)
    return nullopt;
  vector<Text> parts{{}};
  for (size_t i = 0; i < title.size(); ++i) {
    if (i && i + 1 < title.size() && among(title[i], U"-–—|·•") &&
        isSpace(title[i - 1]) && isSpace(title[i + 1]))
      parts.emplace_back();
    else
      parts.back() += title[i];
  }
  Text kept;
  bool dropped = false;
  for (auto &part : parts) {
    Text rest;
    size_t holes = 0;
    for (size_t i = 0; i < part.size();) {
      const auto end = part[i] == '{' ? part.find(U'}', i) : Text::npos;
      if (end != Text::npos && placeholder(View(part).substr(i, end - i + 1))) {
        ++holes;
        rest += U' ';
        i = end + 1;
      } else {
        rest += part[i++];
      }
    }
    if (holes > wordsOf(utf8(rest)).size()) {
      dropped = true;
      continue;
    }
    const auto start = find_if_not(part.begin(), part.end(), isSpace);
    const auto stop = find_if_not(part.rbegin(), part.rend(), isSpace).base();
    if (start >= stop)
      continue;
    if (!kept.empty())
      kept += U" · ";
    kept.append(start, stop);
  }
  return dropped ? optional(kept) : nullopt;
}

// The map came from a client, so any of it can have the wrong shape.
json *member(json *object, const char *key) {
  return object && object->is_object() && object->contains(key)
             ? &object->at(key)
             : nullptr;
}
void each(json *list, const function<void(json &)> &use) {
  if (list && list->is_array())
    for (auto &item : *list)
      if (item.is_object())
        use(item);
}
void change(json *object, const char *key, const function<Text(View)> &by) {
  if (auto *field = member(object, key); field && field->is_string())
    *field = utf8(by(codePoints(field->get_ref<const string &>())));
}
string stringAt(const json &object, const char *key) {
  return object.contains(key) && object.at(key).is_string()
             ? object.at(key).get<string>()
             : "";
}

void strings(const json &value, string &out) {
  if (value.is_string())
    out += value.get_ref<const string &>() + "\n";
  else if (value.is_number())
    out += value.dump() + "\n";
  else if (value.is_structured())
    for (const auto &[key, item] : value.items()) {
      if (value.is_object())
        out += key + "\n";
      strings(item, out);
    }
}
} // namespace

set<u32string> wordsOf(const string &text) {
  static const set<Text> common = [] {
    set<Text> words;
    for (auto &word : split(
             U"the and for are was were what when where which who how why with "
             U"from this that these those have has had you your yours our ours "
             U"their them they she him her his its into onto about there here "
             U"then than can could would should will shall may might not but "
             U"any all some one two get got let just like want need find show "
             U"tell please does did done",
             U' '))
      words.insert(std::move(word));
    return words;
  }();
  set<Text> words;
  eachRun(codePoints(text), [&](View run, bool word) {
    if (!word || run.size() < 3)
      return;
    auto found = lower(Text(run));
    if (!common.contains(found))
      words.insert(std::move(found));
  });
  return words;
}

set<u32string> everyWordOf(const string &text) {
  set<Text> words;
  for (const auto &spelled : {codePoints(text), foldText(text)}) // José is jose too
    eachRun(spelled, [&](View run, bool word) {
      if (word)
        words.insert(lower(Text(run)));
    });
  return words;
}

void PersonalTerms::hear(const string &message) {
  for (auto &word : wordsOf(message)) {
    if (said.size() >= mostSaid)
      break;
    said.insert(word);
  }
}

void PersonalTerms::type(const string &value) {
  const auto start = value.find_first_not_of(" \t\r\n");
  if (start == string::npos)
    return;
  const auto text =
      value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
  hear(text);
  typedWords.merge(everyWordOf(text));
  // Shorter values ("11") would take the site's own words with them.
  if (codePoints(text).size() < 3 ||
      find(typed.begin(), typed.end(), text) != typed.end())
    return;
  typed.push_back(text);
  if (typed.size() > mostTyped)
    typed.pop_front();
}

void PersonalTerms::choose(const string &value) {
  const auto start = value.find_first_not_of(" \t\r\n");
  if (start == string::npos)
    return;
  const auto text =
      value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
  // As with what's typed, "2" and "No" would take the site's own words along.
  const auto plain = codePoints(text);
  if (plain.size() < (unspaced(plain) ? 2 : 3))
    return;
  hear(text);
  if (find(chosen.begin(), chosen.end(), text) != chosen.end())
    return;
  chosen.push_back(text);
  if (chosen.size() > mostTyped)
    chosen.pop_front();
}

// Entries in alongside are already saved. They aren't changed here, but what
// their addresses hold is known to be personal.
static void strip(json &map, const PersonalTerms &terms, json *alongside) {
  Generalizer g(terms);
  const auto path = [&](View v) { return g.address(v); };
  const auto prose = [&](View v) { return g.prose(v); };
  const auto text = [&](View v) { return g.plain(v); };
  const auto id = [&](View v) {
    auto out = g.plain(v);
    erase_if(out, [](char32_t c) { return c == '{' || c == '}'; });
    return lower(std::move(out));
  };
  auto *sections = member(&map, "sections"), *workflows = member(&map, "workflows");
  auto *extras = member(&map, "x-skink");
  auto *guide = member(extras, "guide");
  const auto eachStep = [&](const function<void(json &, json *)> &use) {
    each(workflows, [&](json &workflow) {
      each(member(&workflow, "steps"), [&](json &step) {
        use(step, member(member(&step, "x-skink"), "action"));
      });
    });
  };

  // Addresses first: an id in one can appear in any name or title.
  each(sections, [&](json &section) {
    const auto url = stringAt(section, "url");
    change(&section, "url", path);
    if (stringAt(section, "url") != url) {
      section["urlPattern"] = section.at("url");
      section.erase("url");
    } else {
      change(&section, "urlPattern", path);
    }
  });
  eachStep([&](json &, json *action) { change(action, "url", path); });
  each(member(alongside, "sections"), [&](json &section) {
    for (auto key : {"url", "urlPattern"})
      g.address(codePoints(stringAt(section, key)));
  });
  each(member(alongside, "workflows"), [&](json &workflow) {
    each(member(&workflow, "steps"), [&](json &step) {
      if (auto *action = member(member(&step, "x-skink"), "action"))
        if (action->is_object())
          g.address(codePoints(stringAt(*action, "url")));
    });
  });
  change(guide, "text", prose);
  each(member(guide, "topics"), [&](json &topic) {
    change(&topic, "text", prose);
    change(&topic, "description", prose);
  });
  Generalizer::longestFirst(g.ids);

  change(guide, "text", text);
  each(member(guide, "topics"), [&](json &topic) {
    for (auto key : {"title", "description", "text"})
      change(&topic, key, text);
  });
  each(member(extras, "tools"),
       [&](json &tool) {
         // The user reads this when asked to allow the tool, so "sea" mustn't
         // break up "search".
         change(&tool, "description", [&](View value) {
           Text out;
           eachRun(withoutEmails(value), [&](View run, bool word) {
             out += word && longNumber(run) ? View(U"{id}") : run;
           });
           return withoutChosen(withoutWhole(out, terms.typed), terms.chosen);
         });
       });
  for (auto key : {"name", "description"})
    change(member(&map, "site"), key, text);
  const auto title = [&](json &entry, const function<Text(View)> &fallback) {
    change(&entry, "title", [&](View value) {
      auto plain = g.plain(value);
      const auto part = readablePart(plain);
      return part ? fallback(*part) : plain;
    });
  };
  each(sections, [&](json &section) {
    change(&section, "id", id);
    title(section, [&](View site) {
      if (!site.empty())
        return Text(site) + U" page";
      for (auto key : {"url", "urlPattern", "id"})
        if (const auto name = stringAt(section, key); !name.empty())
          return codePoints(name);
      return Text(U"A page");
    });
    change(&section, "summary", text);
  });
  each(workflows, [&](json &workflow) {
    change(&workflow, "id", id);
    title(workflow, [](View site) {
      return site.empty() ? Text(U"Steps that worked on this site")
                          : U"Reach a " + Text(site) + U" page";
    });
  });
  eachStep([&](json &step, json *action) {
    change(&step, "section", id);
    // Part of a tool's name isn't a name. Without all of it, only that one was used.
    change(&step, "tool", [&](View value) { return g.plain(value) == value ? Text(value) : Text(U"{tool}"); });
    change(&step, "hint", text);
    change(member(&step, "x-skink"), "expect", text);
    for (auto key : {"name", "under"})
      change(action, key, text);
    // A step keeps where to type, never what was typed.
    change(action, "text", [](View value) {
      return placeholder(value) ? Text(value) : Text(U"{value}");
    });
  });
}

void generalizeMap(json &map, const PersonalTerms &terms, const json &stored) {
  const auto eachSection = [&](const function<void(json &)> &use) {
    each(member(&map, "sections"), use);
  };
  const auto eachStep = [&](const function<void(json &)> &use) {
    each(member(&map, "workflows"),
         [&](json &workflow) { each(member(&workflow, "steps"), use); });
  };
  vector<string> before, wanted;
  eachSection([&](json &section) { before.push_back(stringAt(section, "id")); });
  eachStep([&](json &step) { wanted.push_back(stringAt(step, "section")); });

  // Each entry goes in one of two maps, and leaves null in the other.
  json kept = map;
  vector<json::json_pointer> unchanged;
  const auto sort = [&](const json::json_pointer &at, bool same) {
    (same ? map : kept)[at] = nullptr;
    if (same)
      unchanged.push_back(at);
  };
  for (auto name : {"/site", "/sections", "/workflows", "/x-skink/tools",
                    "/x-skink/guide/text", "/x-skink/guide/topics"}) {
    const json::json_pointer place(name);
    if (!map.contains(place))
      continue;
    const json old = stored.contains(place) ? stored.at(place) : json();
    if (!map.at(place).is_array()) {
      sort(place, map.at(place) == old);
      continue;
    }
    for (size_t i = 0; i < map.at(place).size(); ++i)
      sort(place / i, old.is_array() && find(old.begin(), old.end(),
                                             map.at(place)[i]) != old.end());
  }
  // These two are the placeholders' own names, and say nothing about anyone.
  auto fresh = terms;
  erase_if(fresh.typed, [](const string &value) {
    const auto text = lower(codePoints(value));
    return text == U"value" || text == U"email";
  });
  // One typed word, such as "shoes", is as likely to be the site's as the
  // user's, so on its own it doesn't change what's already saved.
  auto old = fresh;
  old.said.clear();
  for (auto *values : {&old.typed, &old.chosen})
    erase_if(*values, [](const string &value) {
      return value.find_first_of(" \t\r\n0123456789@") == string::npos;
    });
  strip(map, fresh, &kept);
  strip(kept, old, nullptr);
  for (const auto &at : unchanged)
    map[at] = std::move(kept[at]);

  // A step names its section by id, and either may have been renamed alone.
  std::map<string, string> renamed;
  size_t i = 0;
  eachSection([&](json &section) {
    renamed.emplace(before[i++], stringAt(section, "id"));
  });
  i = 0;
  eachStep([&](json &step) {
    if (const auto it = renamed.find(wanted[i++]);
        it != renamed.end() && !it->second.empty() && step.contains("section"))
      step["section"] = it->second;
  });
}

bool holdsPersonal(const json &value, const PersonalTerms &terms) {
  string all;
  strings(value, all);
  const auto text = codePoints(all);
  return holdsEmail(text) || withoutWhole(text, terms.typed) != text ||
         withoutChosen(text, terms.chosen) != text;
}
