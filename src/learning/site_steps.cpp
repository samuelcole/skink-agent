#include "site_steps.h"
#include "page_kinds.h"
#include "site_guides.h"
#include "platform/text.h"
#include "tools/bot_check.h"
#include "tools/lookup.h"
#include <algorithm>
#include <cctype>
#include <optional>
#include <regex>
#include <set>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMostEntries = 60;
constexpr const char *kReadHint = "Read what the page shows";
string pathOf(const string &url) {
  const size_t start = url.find_first_of("/?#", url.find("://") + 3);
  if (start == string::npos || url[start] != '/')
    return "/";
  return url.substr(start, url.find_first_of("?#", start) - start);
}

string queryOf(const string &url) {
  const size_t hash = min(url.find('#'), url.size()), start = url.find('?');
  return start < hash ? url.substr(start + 1, hash - start - 1) : "";
}

// Letters only: the leak check turns any word with four digits into {id}.
string lettersHash(const string &text) {
  uint32_t h = 5381;
  for (const unsigned char c : text)
    h = (h * 33) ^ c;
  string out;
  do {
    out += static_cast<char>('a' + h % 26);
    h /= 26;
  } while (h);
  return out;
}

// A path is not a slug: / and /home, or /a/b and /a-b, must not
// inherit each other's successful visits.
string sectionId(const string &path) { return "page-" + lettersHash(path); }

vector<string> partsOf(const string &path) {
  vector<string> parts{""};
  for (const char c : path.substr(0, path.find('?')))
    if (c == '/')
      parts.emplace_back();
    else
      parts.back() += c;
  return parts;
}

// The person's words, and what the site's notes already name without them. A
// name gets into the notes only from a task where nobody said it, so saying it
// later tells nothing new.
struct Own {
  const set<u32string> &words;
  set<pair<string, string>> controls; // role and name
  vector<vector<string>> paths;
  const set<u32string> *published = nullptr;
  // Whether the site itself publishes every word of this part of an address.
  bool sites(const string &part) const {
    if (!published)
      return false;
    const auto text = codePoints(percentDecoded(part));
    size_t letters = count_if(text.begin(), text.end(), [](char32_t c) { return isWord(c) || isMark(c); });
    // wordsOf() leaves out short and common words. One of those isn't known.
    for (const auto &word : wordsOf(utf8(text))) {
      if (!published->contains(word) || word.size() > letters)
        return false;
      letters -= word.size();
    }
    return !text.empty() && !letters;
  }
  Own(const set<u32string> &words, const json &guide, const set<u32string> *published)
      : words(words), published(published) {
    if (!guide.is_object())
      return;
    const auto said = [](const json &one) { return one.value("/x-skink/said"_json_pointer, false); };
    for (const auto &section : guide.at("sections"))
      for (const char *key : {"url", "urlPattern"})
        if (section.contains(key) && !said(section))
          paths.push_back(partsOf(section.at(key)));
    for (const auto &workflow : guide.at("workflows"))
      for (const auto &step : workflow.at("steps")) {
        const auto action = step.value("/x-skink/action"_json_pointer, json::object());
        if (action.contains("role") && !said(workflow))
          controls.insert({action.value("role", ""), action.value("name", "")});
      }
  }
  // Whether the notes have this part of an address, in the same place.
  bool named(const vector<string> &parts, size_t at) const {
    return any_of(paths.begin(), paths.end(), [&](const auto &path) {
      if (path.size() <= at || path[at] != parts[at])
        return false;
      for (size_t i = 0; i < at; ++i)
        if (path[i] != parts[i] && path[i] != "{name}" && parts[i] != "{name}")
          return false;
      return true;
    });
  }
};

// A page can write any role it likes. These say nothing about anyone.
bool knownRole(const string &role) {
  static const set<string> roles{
      "article", "button", "cell", "checkbox", "columnheader", "combobox", "gridcell", "heading", "img", "input",
      "link", "listbox", "listitem", "menuitem", "menuitemcheckbox", "menuitemradio", "option", "radio", "row",
      "rowheader", "searchbox", "select", "slider", "spinbutton", "summary", "switch", "tab", "textarea", "textbox",
      "treeitem"};
  return roles.contains(role);
}

// A part this file leaves blank, whole. Text a page wrote that only looks like
// one, as in "Select {Li}", isn't.
bool ourBlank(const string &text) {
  static const set<string> blanks{"{n}", "{name}", "{words}", "{text}", "{heading}", "{tool}", "{item}"};
  return blanks.contains(text) ||
         (text.size() > 2 && text.front() == '{' && text.back() == '}' && knownRole(text.substr(1, text.size() - 2)));
}

// Controls are named by the site's interface. Anything else (a link, a list
// item, a cell) is named by the page's content, which on a signed-in page is
// the user's own: their events, files and orders.
string stepName(const SiteTrace::Entry &step, const Own &own, bool &said) {
  static const set<string> controls{
      "button", "tab", "menuitem", "menuitemcheckbox", "menuitemradio",
      "searchbox", "textbox", "combobox", "checkbox", "radio", "switch",
      "slider", "spinbutton"};
  if (controls.contains(step.role) && (!holdsOwnWord(step.name, own.words) || own.controls.contains({step.role, step.name})))
    return step.name;
  static const set<string> buttonOrBox{"button", "textbox", "searchbox", "combobox"};
  if (buttonOrBox.contains(step.role)) {
    said = true;
    return step.name;
  }
  return knownRole(step.role) ? "{" + step.role + "}" : "{item}";
}

string trimmedLower(const string &text) {
  const auto start = text.find_first_not_of(" \t\r\n");
  if (start == string::npos)
    return "";
  return utf8(lower(codePoints(text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1))));
}

// The part of a query that held what the person was looking for. An address's
// other parts are where account and session details live, so they never go in.
//
// It's the one field that holds what was typed on this site before the page came,
// but for capitals and spaces around it, whatever the site calls it. A word the
// question shares with a category or a sort order is no evidence, and neither are
// two fields that both match, or an address opened without typing. Nor is a page
// that was open already: something was done after the typing, and it led here from
// another address.
string searchKey(const SiteTrace::Entry &page, const SiteTrace &trace) {
  const string &query = page.query;
  static const regex plain("[A-Za-z][A-Za-z0-9_.-]{0,29}");
  const auto cameAfter = [&](size_t typing) {
    if (page.after <= typing)
      return false;
    bool elsewhere = false;
    for (const auto *list : {&trace.steps, &trace.reads})
      for (const auto &entry : *list)
        if (entry.origin == page.origin && !entry.path.empty() && entry.after < typing) {
          if (entry.path == page.path && entry.query == page.query)
            return false;
          elsewhere = true;
        }
    return elsewhere;
  };
  set<string> typed;
  for (const auto &text : trace.typed)
    if (const auto value = trimmedLower(text.text);
        !value.empty() && text.origin == page.origin && cameAfter(text.after))
      typed.insert(value);
  vector<string> found;
  for (size_t from = 0; from < query.size();) {
    const size_t end = min(query.find('&', from), query.size());
    const string pair = query.substr(from, end - from);
    from = end + 1;
    const size_t is = pair.find('=');
    if (is == string::npos || !regex_match(pair.substr(0, is), plain))
      continue;
    const string key = pair.substr(0, is);
    string value = pair.substr(is + 1);
    replace(value.begin(), value.end(), '+', ' ');
    if (typed.contains(trimmedLower(percentDecoded(value))))
      found.push_back(key);
  }
  return found.size() == 1 ? found.front() : "";
}

// One rule, whether or not the person is signed in: Sam's choice.
//
// Nothing if the page can't be described safely: a title is what shows that a
// nested part, as in /projects/violet, names one page of a kind.
optional<PageKind> kindOf(const SiteTrace &trace, const SiteTrace::Entry &page, const Own &own) {
  const auto kindWith = [&](const string &title) {
    return pageKind(page.origin, page.path, title, false, [&](const string &part) { return own.sites(part); });
  };
  // Only public words make a supported search path, so no title is needed.
  if (const auto key = searchKey(page, trace); !key.empty()) {
    const auto pattern = page.path + "?" + key + "={words}";
    if (supportedSearch(pattern)) {
      PageKind kind;
      kind.path = pattern;
      kind.title = titleFromPath(page.path);
      kind.pattern = true;
      kind.blank = "the words to look for";
      return kind;
    }
  }
  // Every title seen at this path counts, the page's own first. One may be
  // missing, as on a later part of a snapshot, or say only "Loading".
  vector<string> titles;
  if (!page.title.empty())
    titles.push_back(page.title);
  for (const auto *list : {&trace.reads, &trace.steps})
    for (auto entry = list->rbegin(); entry != list->rend(); ++entry)
      if (entry->origin == page.origin && entry->path == page.path && !entry->title.empty())
        titles.push_back(entry->title);
  if (titles.empty() && count(page.path.begin(), page.path.end(), '/') > 1)
    return nullopt;
  for (const auto &title : titles)
    if (auto kind = kindWith(title); kind.pattern)
      return kind;
  auto kind = kindWith(titles.empty() ? "" : titles.front());
  if (!kind.pattern)
    kind.title = titleFromPath(page.path);
  return kind;
}

// The same page, with {name} for each part that holds the person's words.
// A search keeps its path, which has only words from plainSearchPath().
bool hideOwn(PageKind &kind, const string &origin, const Own &own, bool &said) {
  if (const auto query = kind.path.find('?'); query != string::npos) {
    if (!holdsOwnWord(kind.path.substr(query + 1, kind.path.find('=', query) - query - 1), own.words))
      return false;
    kind = {kind.path.substr(0, query), false, kind.title, ""};
    return true;
  }
  auto parts = partsOf(kind.path);
  string path;
  bool hidden = false;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (!ourBlank(parts[i]) && holdsOwnWord(parts[i], own.words) && !own.named(parts, i) && !own.sites(parts[i])) {
      if (i == 1) {
        said = true;
        path += "/" + parts[i];
        continue;
      }
      parts[i] = "{name}";
      hidden = true;
    }
    path += (i ? "/" : "") + parts[i];
  }
  if (hidden)
    kind = pageKind(origin, path, "", false, [&](const string &part) { return own.sites(part); });
  return hidden;
}

json sectionFor(const PageKind &kind, bool said) {
  json section = {{"id", sectionId(kind.path)},
                  {"title", kind.title},
                  {kind.pattern ? "urlPattern" : "url", kind.path}};
  if (!kind.blank.empty())
    section["blank"] = kind.blank;
  if (said)
    section["said"] = true;
  return section;
}

} // namespace

string resultSite(const string &tool, const string &result) {
  string address;
  if (tool == "pages__webpane_open") {
    address = openedPage(result);
  } else if (tool == "pages__webpane_read" || tool == "pages__webpane_snapshot") {
    constexpr string_view url = "\n\nURL: ";
    if (const auto a = result.find(url); a != string::npos && result.find('\n') == a)
      address = result.substr(a + url.size(), result.find('\n', a + url.size()) - a - url.size());
  }
  const auto host = address.find("://");
  return host == string::npos ? "" : address.substr(0, address.find_first_of("/?#", host + 3));
}

void SiteTrace::observe(const string &tool, const string &result) {
  if (tool == "pages__webpane_open") {
    const auto url = openedPage(result);
    if (url.empty())
      return;
    const auto body = json::parse(result);
    const auto title = body.find("title");
    open(url, title != body.end() && title->is_string() ? title->get<string>() : "");
    return;
  }
  if (tool != "pages__webpane_read" && tool != "pages__webpane_snapshot")
    return;
  // Both host replies put the URL on its own line after the warning.
  constexpr string_view url = "\n\nURL: ", title = "\n\nTitle: ", body = "\n\nPage text:\n";
  const auto a = result.find(url);
  if (a == string::npos || result.find('\n') != a)
    return;
  const auto next = result.find('\n', a + url.size());
  const string address = result.substr(a + url.size(), next - a - url.size());
  if (tool == "pages__webpane_snapshot") {
    // A snapshot after a click or form submission may be the only read
    // of the resulting page. Never learn labels from the outline itself.
    if (next != string::npos && !steps.empty() && steps.back().what != "open") {
      // Fresh snapshots carry a JSON string. Later parts have no title;
      // using the path as its own title would generalize every segment.
      string heading;
      if (result.compare(next, title.size(), title) == 0) {
        const auto from = next + title.size();
        const auto line = result.substr(from, result.find('\n', from) - from);
        if (line.starts_with('"')) {
          const auto parsed = json::parse(line, nullptr, false);
          if (parsed.is_string())
            heading = parsed.get<string>();
        }
      }
      read(address, heading);
    }
    return;
  }
  const auto b = result.find(title), c = result.find(body);
  if (b == string::npos || c == string::npos || !(a < b && b < c) || next != b ||
      result.find('\n', b + title.size()) != c)
    return;
  read(result.substr(a + url.size(), b - a - url.size()),
       result.substr(b + title.size(), c - b - title.size()));
}

void SiteTrace::open(const string &url, const string &title, int status) {
  const string origin = siteOrigin(url);
  if (status >= 400 || !publicSite(origin) || isBotCheck(url, title) ||
      steps.size() == kMostEntries)
    return;
  steps.push_back({origin, "open", pathOf(url), queryOf(url), title, "", "", "", "", steps.size(), url});
}

void SiteTrace::act(const string &origin, const string &what, const string &role,
                    const string &name, const string &under, const string &key,
                    const string &text) {
  if (!publicSite(origin) || steps.size() == kMostEntries || (what == "press" && key.empty()))
    return;
  steps.push_back({origin, what, "", "", "", role, name, under, key});
  if (what == "type" && !text.empty())
    typed.push_back({origin, text, steps.size()});
}

void SiteTrace::read(const string &url, const string &title) {
  const string origin = siteOrigin(url);
  if (!publicSite(origin) || isBotCheck(url, title) || reads.size() == kMostEntries)
    return;
  reads.push_back({origin, "read", pathOf(url), queryOf(url), title, "", "", "", "", steps.size(), url});
}

void SiteTrace::publish(const string &origin, const string &text) {
  constexpr size_t most = 3000;
  if (!publicSite(origin))
    return;
  auto &words = published[origin];
  for (const auto &word : wordsOf(text))
    if (words.size() < most)
      words.insert(word);
}

void SiteTrace::keepPage(const string &origin, const string &text) {
  constexpr size_t most = 24576;
  if (!publicSite(origin) || text.size() > most)
    return;
  pages.emplace_back(origin, text);
  size_t size = 0;
  for (const auto &[site, words] : pages)
    size += words.size();
  while (size > 4 * most) {
    size -= pages.front().second.size();
    pages.erase(pages.begin());
  }
}

void SiteTrace::tool(const string &name) {
  constexpr string_view mark = "_page__";
  const auto at = name.find(mark);
  if (at == string::npos || steps.size() == kMostEntries)
    return;
  // The site whose page was open last, if the tool is its.
  const auto page = find_if(steps.rbegin(), steps.rend(), [](const Entry &e) { return e.what == "open"; });
  string origin = page == steps.rend() ? "" : page->origin;
  if (!reads.empty() && (page == steps.rend() || reads.back().after > page->after))
    origin = reads.back().origin;
  if (origin.empty() || !siteToolFrom(name, origin.substr(origin.find("://") + 3)))
    return;
  steps.push_back({origin, "tool", "", "", "", "", name.substr(at + mark.size())});
}

// "messageLi" and "message_li" as "message Li".
static string apart(const string &name) {
  string words;
  for (size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = name[i];
    if (i && isupper(c) && islower(static_cast<unsigned char>(name[i - 1])))
      words += ' ';
    words += c == '_' || c == '-' ? ' ' : name[i];
  }
  return words;
}

// Its name, unless it holds the person's words or a number that may be theirs.
static string toolName(const string &name, const set<u32string> &own) {
  const auto digits = count_if(name.begin(), name.end(), [](unsigned char c) { return isdigit(c); });
  return digits > 3 || name.size() > 64 || holdsOwnWord(apart(name), own) ? "{tool}" : name;
}

bool holdsOwnWord(const string &text, const set<u32string> &own) {
  const u32string plain = lower(codePoints(percentDecoded(text)));
  u32string word;
  const auto theirs = [&] {
    if (word.empty())
      return false;
    // Some languages write no space between words, so one can sit inside what
    // looks like a longer one, on either side.
    const bool unspaced = any_of(word.begin(), word.end(), [](char32_t c) { return c >= 0x0E00; });
    return any_of(own.begin(), own.end(), [&](const u32string &said) {
      return said == word || (said.size() >= 5 && word.find(said) != u32string::npos) ||
             (unspaced && (said.find(word) != u32string::npos || word.find(said) != u32string::npos));
    });
  };
  for (const char32_t c : plain) {
    if (isWord(c) || isMark(c)) {
      word += c;
      continue;
    }
    if (theirs())
      return true;
    word.clear();
  }
  return theirs();
}

// Only its letters and digits, plainly spelled, with one space for each gap.
static u32string spelled(const string &text) {
  u32string out;
  for (const char32_t c : foldText(text))
    if (isWord(c))
      out += c;
    else if (!out.empty() && out.back() != U' ')
      out += U' ';
  if (!out.empty() && out.back() == U' ')
    out.pop_back();
  return out;
}

// Whether a text holds the whole of what was typed: as whole words, or from five
// letters on inside a longer word or without its gaps, as in /anamarlowe.
static bool holdsTyped(const string &text, const vector<string> &typed) {
  const auto closed = [](u32string words) {
    erase(words, U' ');
    return words;
  };
  const string plain = percentDecoded(text);
  for (const auto &one : {plain, apart(plain)}) {
    const auto words = U' ' + spelled(one) + U' ', whole = closed(words);
    for (const auto &value : typed) {
      const auto sought = spelled(value), joined = closed(sought);
      if (joined.size() < 3)
        continue; // "11" would take the site's own words with it
      const bool unspaced = any_of(joined.begin(), joined.end(), [](char32_t c) { return c >= 0x0E00; });
      if (words.find(U' ' + sought + U' ') != u32string::npos ||
          ((joined.size() >= 5 || unspaced) && whole.find(joined) != u32string::npos))
        return true;
    }
  }
  return false;
}

// Everything a page, a site or the AI wrote in what a task would add: addresses,
// names, keys and tools. Titles and ids are made from those, and the rest is
// written here. A field nobody thought of is looked at too.
bool addsTyped(const json &added, const vector<string> &typed) {
  static const set<string> made{"id", "section", "title", "blank", "hint", "do", "role", "source"};
  if (added.is_string())
    return !ourBlank(added) && holdsTyped(added, typed);
  if (!added.is_structured())
    return false;
  for (const auto &[key, value] : added.items()) {
    if (added.is_object() && made.contains(key))
      continue;
    if (key == "url" || key == "urlPattern") {
      const string address = value;
      string own;
      for (const auto &part : partsOf(address))
        own += "/" + (ourBlank(part) ? "" : part);
      if (const auto query = address.find('?'); query != string::npos)
        own += "/" + address.substr(query + 1, address.rfind("={words}") - query - 1);
      if (holdsTyped(own, typed))
        return true;
    } else if (addsTyped(value, typed))
      return true;
  }
  return false;
}

json induce(const SiteTrace &trace, const string &origin, const PersonalTerms &,
            const set<u32string> &words, const json &guide) {
  using Entry = SiteTrace::Entry;
  const auto known = trace.published.find(origin);
  const Own own(words, guide, known == trace.published.end() ? nullptr : &known->second);
  size_t ordinary = 0;
  bool said = false; // whether a word of theirs stayed only because they said it
  bool hidden = false; // whether the person's words were left out of a name
  vector<Entry> entries;
  for (const auto &entry : trace.steps) {
    if (entry.origin != origin)
      continue;
    // The same thing twice in a row is once.
    if (!entries.empty() && entries.back().what == entry.what &&
        (entry.what == "open" ? entries.back().path == entry.path &&
                                    entries.back().query == entry.query
                              : entries.back().role == entry.role &&
                                    entries.back().name == entry.name &&
                                    entries.back().key == entry.key))
      continue;
    entries.push_back(entry);
  }
  json sections = json::array(), workflows = json::array();
  const auto addSection = [&](const PageKind &kind, bool theirs) {
    said = said || theirs;
    const auto next = sectionFor(kind, theirs);
    const auto same = find_if(sections.begin(), sections.end(), [&](const json &s) {
      return s.at("id") == next.at("id");
    });
    if (same == sections.end())
      sections.push_back(next);
  };
  string lastTitle;
  json steps = json::array(), identity = json::array();
  for (const auto &entry : entries) {
    json action, section;
    if (entry.what == "open") {
      auto kind = kindOf(trace, entry, own);
      if (!kind)
        return nullptr;
      bool theirs = false;
      hideOwn(*kind, origin, own, theirs);
      addSection(*kind, theirs);
      lastTitle = kind->title;
      section = sectionId(kind->path);
      action = {{"do", "open"}, {"url", kind->path}};
    } else if (steps.empty()) {
      // A workflow starts where a page was opened, not with a click left over
      // from the page before.
      continue;
    } else if (entry.what == "tool") {
      // What it did is the site's own. Only that it was used here is noted.
      const json step = {{"tool", toolName(entry.name, words)}};
      hidden = hidden || (step.at("tool") == "{tool}" && entry.name != "{tool}");
      identity.push_back(step);
      steps.push_back(step);
      continue;
    } else {
      action = {{"do", entry.what}, {"role", knownRole(entry.role) ? entry.role : "item"}, {"name", stepName(entry, own, said)}};
      hidden = hidden || (action.at("name") != entry.name && holdsOwnWord(entry.name, words));
      if (entry.what == "type")
        action["text"] = "{text}";
      if (entry.what == "press")
        action["key"] = entry.key;
    }
    ++ordinary;
    json step = {{"action", action}};
    if (!section.is_null())
      step["section"] = section;
    // The heading above a step is a hint that may or may not be known, so it
    // isn't part of what makes two runs the same workflow.
    identity.push_back(step);
    if (!entry.under.empty())
      step["action"]["under"] = "{heading}";
    steps.push_back(step);
  }
  // One step after the opening page teaches nothing the section doesn't.
  // Without steps, reading the last kind of page opened is the task.
  const auto lastRead = find_if(trace.reads.rbegin(), trace.reads.rend(),
                                [&](const Entry &r) { return r.origin == origin && r.after == trace.steps.size(); });
  json read;
  if (lastRead != trace.reads.rend()) {
    auto kind = kindOf(trace, *lastRead, own);
    if (!kind)
      return nullptr;
    bool theirs = false;
    hideOwn(*kind, origin, own, theirs);
    addSection(*kind, theirs);
    read = {{"id", "learned-read-" + lettersHash(kind->path)},
            {"title", "Read " + kind->title},
            {"steps",
             {{{"section", sectionId(kind->path)},
               {"action", {{"do", "open"}, {"url", kind->path}}}},
              {{"hint", kReadHint}}}}};
  }
  // Nor do a page and its tools: they're offered whenever it's open.
  if (steps.size() >= 3 && ordinary >= 2) {
    // A form can reach its results without another open. Associate the
    // final read with this workflow and its identity, not just the form.
    if (!read.is_null()) {
      const auto &section = read.at("steps").front().at("section");
      identity.push_back({{"read", section}});
      steps.push_back({{"section", section}, {"hint", kReadHint}});
    }
    workflows.push_back({{"id", "learned-" + lettersHash(identity.dump())},
                         {"title", lastTitle.empty() ? "Steps that worked on this site"
                                                     : "Reach " + lastTitle},
                         {"steps", steps}});
  } else if (!read.is_null())
    workflows.push_back(read);
  for (auto &workflow : workflows)
    workflow.update({{"hidden", hidden}, {"said", said}});
  if (sections.empty() && workflows.empty())
    return nullptr;
  return {{"sections", sections}, {"workflows", workflows}};
}
