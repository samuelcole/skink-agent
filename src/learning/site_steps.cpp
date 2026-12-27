#include "site_steps.h"
#include "page_kinds.h"
#include "site_guides.h"
#include "platform/text.h"
#include "tools/bot_check.h"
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

// Controls are named by the site's interface. Anything else (a link, a list
// item, a cell) is named by the page's content, which on a signed-in page is
// the user's own: their events, files and orders.
string stepName(const SiteTrace::Entry &step, const set<u32string> &own) {
  static const set<string> controls{
      "button", "tab", "menuitem", "menuitemcheckbox", "menuitemradio",
      "searchbox", "textbox", "combobox", "checkbox", "radio", "switch",
      "slider", "spinbutton"};
  if (controls.contains(step.role) && !holdsOwnWord(step.name, own))
    return step.name;
  const bool word = !step.role.empty() &&
                    all_of(step.role.begin(), step.role.end(),
                           [](char c) { return c >= 'a' && c <= 'z'; });
  return word ? "{" + step.role + "}" : "{item}";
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
// After typing, it's the one field that holds exactly what was typed. A word
// the question shares with a category or a sort order is no evidence, and
// neither are two fields that both match. An address opened without typing
// needs a field whose name can only mean a search.
string searchKey(const string &query, const SiteTrace &trace, const PersonalTerms &terms) {
  static const regex plain("[A-Za-z][A-Za-z0-9_.-]{0,29}");
  static const set<string> searches{"q", "query", "search", "keywords"};
  set<string> typed;
  for (const auto &text : trace.typed)
    if (const auto value = trimmedLower(text); !value.empty())
      typed.insert(value);
  const bool filled = any_of(trace.steps.begin(), trace.steps.end(),
                             [](const auto &step) { return step.what == "type"; });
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
    const auto decoded = percentDecoded(value);
    const auto words = wordsOf(decoded);
    if (filled ? typed.contains(trimmedLower(decoded))
               : searches.contains(key) && !words.empty() &&
                     all_of(words.begin(), words.end(),
                            [&](const auto &word) { return terms.said.contains(word); }))
      found.push_back(key);
  }
  return found.size() == 1 ? found.front() : "";
}

// Which menus and signs of being signed in a site has isn't known here, so
// every site counts as signed in, with no words of its own. That only makes a
// guide vaguer.
//
// Nothing if the page can't be described safely: a title is what shows that a
// nested part, as in /projects/violet, names one page of a kind.
optional<PageKind> kindOf(const SiteTrace &trace, const SiteTrace::Entry &page,
                          const PersonalTerms &terms) {
  const auto kindWith = [&](const string &title) {
    return pageKind(page.origin, page.path, title, true, [](const string &) { return false; });
  };
  // Only public words make a supported search path, so no title is needed.
  if (const auto key = searchKey(page.query, trace, terms); !key.empty()) {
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

json sectionFor(const PageKind &kind) {
  json section = {{"id", sectionId(kind.path)},
                  {"title", kind.title},
                  {kind.pattern ? "urlPattern" : "url", kind.path}};
  if (!kind.blank.empty())
    section["blank"] = kind.blank;
  return section;
}

} // namespace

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
  steps.push_back({origin, "open", pathOf(url), queryOf(url), title, "", "", "", "", 0, url});
}

void SiteTrace::act(const string &origin, const string &what, const string &role,
                    const string &name, const string &under, const string &key,
                    const string &text) {
  if (!publicSite(origin) || steps.size() == kMostEntries || (what == "press" && key.empty()))
    return;
  steps.push_back({origin, what, "", "", "", role, name, under, key});
  if (what == "type" && !text.empty())
    typed.push_back(text);
}

void SiteTrace::read(const string &url, const string &title) {
  const string origin = siteOrigin(url);
  if (!publicSite(origin) || isBotCheck(url, title) || reads.size() == kMostEntries)
    return;
  reads.push_back({origin, "read", pathOf(url), queryOf(url), title, "", "", "", "", steps.size(), url});
}

bool holdsOwnWord(const string &text, const set<u32string> &own) {
  // Words any site can use. The person will often have said one of them, and it
  // says nothing about them. Anything else they said could be a name.
  static const set<u32string> common = wordsOf(
      "about account accounts add address admin advanced alerts all app apps "
      "archive archives article articles author authors back bag basket "
      "billing blog board book booking bookings books branch branches browse "
      "button buy calendar cancel cart catalog catalogs catalogue categories "
      "category change chat check checkout clear click close closed closes "
      "closing collection collections comment comments community company "
      "compare confirm contact contacts continue copy course courses create "
      "current customer customers daily dashboard data date dates day days "
      "default delete delivery departments description details directory "
      "discover discussion discussions docs document documentation documents "
      "done download downloads draft drafts ebooks edit email emails enter "
      "error event events example exhibitions explore export faq faqs "
      "favorites feature featured features feed feedback field fields file "
      "files fill filter filters find finder first follow following form "
      "forms forum forums free friday gallery games general get group groups "
      "guide guides health help history home hour hours html image images "
      "import inbox index info information input issue issues item items job "
      "jobs join keyword keywords label labels language languages last "
      "latest learn library link links list listing listings lists live load "
      "local location locations log login logout mail main manage map maps "
      "members membership menu message messages monday month monthly more "
      "movies museum music name names new news newest next note notes "
      "notifications now number numbers offer offers online open opened "
      "opening opens option options order orders overview page pages park "
      "parks part parts password pay payment payments people person photo "
      "photos places plan plans play podcast podcasts popular post posts "
      "press preview previous price prices pricing print privacy product "
      "products profile profiles program programs project projects public "
      "publications query question questions rate rating ratings read recent "
      "recipes records register related release releases remove reply report "
      "reports reservations reserve reset resources restaurant result "
      "results return returns review reviews sale sales saturday save saved "
      "schedule school score scores search searches section sections "
      "security see select sell send service services settings share "
      "shipping shop shopping show sign signin signup site sitemap size sort "
      "sorted source start status step steps stock stop store stores stories "
      "story subject subjects submit subscribe summary sunday support switch "
      "tab table tag tags task tasks team teams terms text thursday ticket "
      "tickets time times timetable timetables title titles today tomorrow "
      "tool tools top topic topics total tour tours track training travel "
      "tuesday type update updated updates upload use used user users "
      "version video videos view visit visiting visitor visitors watch "
      "weather web website wednesday week weekend weekly weeks wiki word "
      "words work works write year years yesterday ");
  string bare;
  for (size_t i = 0; i < text.size(); ++i) {
    const auto end = text[i] == '{' ? text.find('}', i) : string::npos;
    if (end != string::npos) {
      bare += ' ';
      i = end;
    } else
      bare += text[i];
  }
  const auto plain = percentDecoded(bare);
  const auto found = wordsOf(plain);
  const auto low = lower(codePoints(plain));
  return any_of(own.begin(), own.end(), [&](const u32string &word) {
    // A longer one counts inside another word too, as in /anamarlowe.
    return !common.contains(word) &&
           (found.contains(word) || (word.size() >= 5 && low.find(word) != u32string::npos));
  });
}

json induce(const SiteTrace &trace, const string &origin, const PersonalTerms &terms,
            const set<u32string> &own) {
  using Entry = SiteTrace::Entry;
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
  const auto addSection = [&](const PageKind &kind) {
    const auto next = sectionFor(kind);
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
      const auto kind = kindOf(trace, entry, terms);
      if (!kind)
        return nullptr;
      addSection(*kind);
      lastTitle = kind->title;
      section = sectionId(kind->path);
      action = {{"do", "open"}, {"url", kind->path}};
    } else if (steps.empty()) {
      // A workflow starts where a page was opened, not with a click left over
      // from the page before.
      continue;
    } else {
      action = {{"do", entry.what}, {"role", entry.role}, {"name", stepName(entry, own)}};
      if (entry.what == "type")
        action["text"] = "{text}";
      if (entry.what == "press")
        action["key"] = entry.key;
    }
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
    const auto kind = kindOf(trace, *lastRead, terms);
    if (!kind)
      return nullptr;
    addSection(*kind);
    read = {{"id", "learned-read-" + lettersHash(kind->path)},
            {"title", "Read " + kind->title},
            {"steps",
             {{{"section", sectionId(kind->path)},
               {"action", {{"do", "open"}, {"url", kind->path}}}},
              {{"hint", kReadHint}}}}};
  }
  if (steps.size() >= 3) {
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
  if (sections.empty() && workflows.empty())
    return nullptr;
  return {{"sections", sections}, {"workflows", workflows}};
}
