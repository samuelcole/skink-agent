#include "disclosure.h"
#include "learning/site_guides.h"
#include "platform/text.h"
#include <algorithm>
#include <optional>
#include <unordered_set>
using namespace std;
using json = nlohmann::json;

namespace {
// A shorter memory ("yes", "Paris") is common in arguments that never came
// from one.
constexpr size_t shortest = 12;
// Any run this long of a longer memory counts as the memory.
constexpr size_t window = 32;

void collect(const json &value, vector<u32string> &out) {
  if (value.is_string()) {
    auto text = value.get<string>();
    // A value inside an address can be encoded more than once.
    for (int depth = 0; depth < 4; ++depth) {
      out.push_back(foldText(text));
      if (text.find('+') != string::npos) {
        auto spaced = text;
        replace(spaced.begin(), spaced.end(), '+', ' ');
        out.push_back(foldText(percentDecoded(spaced)));
      }
      auto decoded = percentDecoded(text);
      if (decoded == text)
        break;
      text = std::move(decoded);
    }
  } else if (value.is_array()) {
    for (const auto &item : value)
      collect(item, out);
  } else if (value.is_object()) {
    for (const auto &[key, item] : value.items()) {
      out.push_back(foldText(key));
      collect(item, out);
    }
  }
}

struct Address {
  // Host, port and path, spelled one way so that two can be compared.
  string key;
  // What an address carries beyond the page it names.
  string rest;
};

optional<Address> parseAddress(string_view text, bool schemeRequired) {
  string lowered(text);
  for (auto &c : lowered)
    if (c >= 'A' && c <= 'Z')
      c += 32;
  size_t start = 0;
  string port;
  if (lowered.starts_with("https://"))
    start = 8, port = ":443";
  else if (lowered.starts_with("http://"))
    start = 7, port = ":80";
  else if (schemeRequired)
    return nullopt;
  const auto pathStart = min(lowered.find_first_of("/?#\\", start), lowered.size());
  const auto pathEnd = min(lowered.find_first_of("?#", pathStart), lowered.size());
  string host = lowered.substr(start, pathStart - start);
  string user;
  if (const auto at = host.rfind('@'); at != string::npos) {
    user = string(text.substr(start, at));
    host.erase(0, at + 1);
  }
  if (!port.empty() && host.ends_with(port))
    host.erase(host.size() - port.size());
  if (host.starts_with("www."))
    host.erase(0, 4);
  const auto name = host.substr(0, host.find(':'));
  const auto dot = name.rfind('.');
  // "3.5" in a memory isn't an address, and "a.b" isn't enough of one.
  if (name.empty() || dot == string::npos || dot == 0 || name.size() - dot < 3 ||
      !all_of(name.begin() + dot + 1, name.end(),
              [](char c) { return c >= 'a' && c <= 'z'; }) ||
      !all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
               c == '-';
      }))
    return nullopt;
  string path = lowered.substr(pathStart, pathEnd - pathStart);
  while (path.ends_with("/"))
    path.pop_back();
  return Address{host + path, user + " " + string(text.substr(pathEnd))};
}

template <class Same> bool namesAnAddress(const string &recalled, const Same &same) {
  static const string breaks = " \t\r\n\"'<>()[]{}`";
  for (size_t i = 0; i < recalled.size();) {
    const auto start = recalled.find_first_not_of(breaks, i);
    if (start == string::npos)
      return false;
    i = min(recalled.find_first_of(breaks, start), recalled.size());
    auto word = recalled.substr(start, i - start);
    // An email address names a person, not a page.
    if (word.find('@') != string::npos)
      continue;
    word.erase(min(word.find_first_of("?#"), word.size()));
    while (!word.empty() && string(".,;:!").find(word.back()) != string::npos)
      word.pop_back();
    if (const auto address = parseAddress(word, false);
        address && same(address->key))
      return true;
  }
  return false;
}

bool namesAddress(const string &recalled, const string &key) {
  return namesAnAddress(recalled, [&](const string &named) { return named == key; });
}

// Going back to a page that a memory names sends the site only the address it
// served, so then only what's added to that address is checked.
string openedAddress(const string &url, const vector<string> &recalled) {
  const auto address = parseAddress(url, true);
  if (address && any_of(recalled.begin(), recalled.end(), [&](auto &text) {
        return namesAddress(text, address->key);
      }))
    return address->rest;
  return url;
}

bool inName(char32_t c) {
  return (c >= U'a' && c <= U'z') || (c >= U'0' && c <= U'9') || c == U'-';
}

// "bbc.com" is in "news.bbc.com" and "bbc.com.evil.example", not in "notbbc.com".
bool names(const u32string &text, const u32string &site) {
  for (size_t at = 0; (at = text.find(site, at)) != u32string::npos; ++at) {
    const auto end = at + site.size();
    if ((at == 0 || !inName(text[at - 1]) || site[0] == U'/') &&
        (end == text.size() || !inName(text[end])))
      return true;
  }
  return false;
}

json member(const json &object, const char *key) {
  return object.is_object() && object.contains(key) ? object.at(key) : json();
}
} // namespace

json outboundArguments(const string &name, const json &args,
                       const vector<string> &recalled) {
  // Reasons for the user, limits and element references stay in the app.
  if (name == "pages__webpane_open") {
    const auto url = member(args, "url");
    return json::array(
        {url.is_string() ? json(openedAddress(url, recalled)) : url,
         member(args, "show"), member(args, "search")});
  }
  if (name == "pages__webpane_act") {
    json texts = json::array();
    const auto actions = member(args, "actions");
    if (actions.is_array())
      for (const auto &action : actions)
        texts.push_back(member(action, "text"));
    return texts;
  }
  if (name == "pages__webpane_read" || name == "pages__webpane_snapshot" ||
      name == "pages__webpane_close" || name == "pages__set_site_level" ||
      // Only what a guide already names can be loaded: see readGuide().
      name == "pages__webpane_guide_read")
    return nullptr;
  // The page never reads the passage, but it sees where it was scrolled to.
  if (name == "pages__webpane_point")
    return member(args, "text");
  if (name == "pages__webpane_tool_run")
    return member(args, "input");
  if (name == "pages__web_search")
    return member(args, "query");
  // Every other tool belongs to a site, which receives all of its arguments.
  return args;
}

bool disclosesMemory(const json &value, const vector<string> &recalled,
                     const vector<string> &typed) {
  if (recalled.empty())
    return false;
  vector<u32string> sent, allowed;
  collect(value, sent);
  for (const auto &text : typed)
    allowed.push_back(foldText(text));
  unordered_set<u32string_view> runs;
  for (const auto &text : sent)
    for (size_t i = 0; i + window <= text.size(); ++i)
      runs.insert(u32string_view(text).substr(i, window));
  const auto theirs = [&](u32string_view part) {
    return any_of(allowed.begin(), allowed.end(), [&](const u32string &text) {
      return text.find(part) != u32string::npos;
    });
  };
  // Built only once something matches: what the user pasted can be long.
  optional<unordered_set<u32string_view>> theirRuns;
  const auto theirRun = [&](u32string_view part) {
    if (!theirRuns) {
      theirRuns.emplace();
      for (const auto &text : allowed)
        for (size_t i = 0; i + window <= text.size(); ++i)
          theirRuns->insert(u32string_view(text).substr(i, window));
    }
    return theirRuns->contains(part);
  };
  for (const auto &memory : recalled) {
    const auto text = foldText(memory);
    if (text.size() < shortest)
      continue;
    if (text.size() < window) {
      if (any_of(sent.begin(), sent.end(), [&](const u32string &part) {
            return part.find(text) != u32string::npos;
          }) &&
          !theirs(text))
        return true;
      continue;
    }
    for (size_t i = 0; i + window <= text.size(); ++i) {
      const auto part = u32string_view(text).substr(i, window);
      if (runs.contains(part) && !theirRun(part))
        return true;
    }
  }
  return false;
}

set<string> sitesIn(const string &text) {
  set<string> found;
  const auto all = foldText(text);
  for (size_t i = 0; i < all.size();) {
    if (!inName(all[i])) {
      ++i;
      continue;
    }
    const auto start = i;
    while (i < all.size() && (inName(all[i]) || (all[i] == U'.' && i + 1 < all.size() && inName(all[i + 1]))))
      ++i;
    string site = utf8(all.substr(start, i - start));
    if (site.starts_with("www."))
      site.erase(0, 4);
    const auto dot = site.rfind('.');
    const auto numbers = [](const string &part) {
      return all_of(part.begin(), part.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; });
    };
    if (dot == string::npos) {
      if (start >= 3 && all.compare(start - 3, 3, U"://") == 0)
        found.insert("//" + site);
    } else if (numbers(site) ? count(site.begin(), site.end(), '.') == 3
                             : site.size() - dot > 2 && !numbers(site.substr(dot + 1))) {
      found.insert(site);
    }
  }
  return found;
}

bool namesVisited(const string &name, const json &args, const set<string> &visited,
                  const vector<string> &typed) {
  if (visited.empty())
    return false;
  // Unchanged: the exception for an address in a memory isn't this one.
  const auto out = outboundArguments(name, args, {});
  vector<u32string> sent, allowed;
  collect(out, sent);
  for (const auto &text : typed)
    allowed.push_back(foldText(text));
  string opened;
  if (const auto url = member(args, "url"); name == "pages__webpane_open" && url.is_string()) {
    opened = siteOrigin(url);
    if (!opened.empty())
      opened.erase(0, opened.find("://") + 3);
    opened.erase(min(opened.find(':'), opened.size()));
  }
  return any_of(visited.begin(), visited.end(), [&](const string &site) {
    // It learns nothing from its own name.
    if (opened == site || "//" + opened == site || opened.ends_with("." + site))
      return false;
    const auto wanted = foldText(site);
    const auto has = [&](const u32string &text) { return names(text, wanted); };
    return any_of(sent.begin(), sent.end(), has) && none_of(allowed.begin(), allowed.end(), has);
  });
}

bool namesRecalledPage(const string &url, const vector<string> &recalled,
                       const vector<string> &typed) {
  const auto address = parseAddress(url, true);
  if (!address)
    return false;
  for (auto key = address->key; key.find('/') != string::npos; key.erase(key.rfind('/'))) {
    const auto names = [&](const string &text) { return namesAddress(text, key); };
    if (any_of(recalled.begin(), recalled.end(), names) && none_of(typed.begin(), typed.end(), names))
      return true;
  }
  return false;
}

bool namesRecalledSite(const string &url, const vector<string> &recalled) {
  const auto address = parseAddress(url, true);
  if (!address)
    return false;
  const auto host = address->key.substr(0, address->key.find('/'));
  return any_of(recalled.begin(), recalled.end(), [&](const string &text) {
    return namesAnAddress(text, [&](const string &named) {
      const auto site = named.substr(0, named.find('/'));
      return host == site || host.ends_with("." + site);
    });
  });
}
