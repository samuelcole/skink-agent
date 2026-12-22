#include "suggestions.h"
#include "agent/check.h"
#include "platform/platform.h"
#include "tasks.h"
#include <algorithm>
#include <ctime>
#include <fstream>
#include <initializer_list>
#include <regex>
#include <set>
#include <vector>
using namespace std;
using json = nlohmann::json;

namespace {
string now() {
  time_t t = time(nullptr);
  tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &t);
#else
  gmtime_r(&t, &utc);
#endif
  char stamp[32];
  strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &utc);
  return stamp;
}

// Exactly one of text or url, valid by the same rules the item list uses.
void checkFields(const json &fields) {
  require(fields.is_object() && fields.size() == 1);
  if (fields.contains("text")) {
    require(fields.at("text").is_string());
    const auto &text = fields.at("text").get_ref<const string &>();
    require(text.size() <= 4096 && text.find('\0') == string::npos &&
            text.find_first_not_of(" \t\r\n") != string::npos);
    return;
  }
  require(fields.contains("url") && fields.at("url").is_string());
  static const regex scheme("^https?://", regex::icase);
  const auto &url = fields.at("url").get_ref<const string &>();
  require(url.size() <= 8192 && regex_search(url, scheme) &&
          ranges::none_of(url, [](unsigned char c) { return c <= ' '; }));
}

// The idea a suggestion or a dismissal stands for: its source and key.
bool sameIdea(const json &a, const json &b) {
  return a.at("source") == b.at("source") && a.at("key") == b.at("key");
}

const json &findRow(const json &rows, const string &id) {
  for (const auto &row : rows)
    if (row.at("identifier") == id)
      return row;
  throw runtime_error("No such item");
}

json without(const json &rows, const string &id) {
  json kept = json::array();
  for (const auto &row : rows)
    if (row.at("identifier") != id)
      kept.push_back(row);
  return kept;
}

// A new suggestion row, its text or url checked by the caller.
json newRow(const string &source, const string &key, const json &fields,
            const optional<string> &reason) {
  json row = {{"identifier", TaskLog::mintIdentifier()},
              {"source", source},
              {"key", key},
              {"created_at", now()}};
  if (fields.contains("text"))
    row["text"] = fields.at("text");
  else
    row["url"] = fields.at("url");
  if (reason)
    row["reason"] = *reason;
  return row;
}
} // namespace

void Suggestions::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "items" / "suggestions.json";
}

bool Suggestions::everUsed() const { return filesystem::exists(file); }

json Suggestions::load() const {
  try {
    if (!filesystem::exists(file))
      return {{"version", 1},
              {"suggestions", json::array()},
              {"dismissed", json::array()}};
    ifstream in(file, ios::binary);
    // A read cut short by an I/O error leaves JSON that doesn't parse.
    auto doc = json::parse(in);
    require(doc.at("version") == 1 && doc.at("suggestions").is_array() &&
            doc.at("dismissed").is_array());
    set<string> seen;
    for (const auto &suggestion : doc.at("suggestions")) {
      for (auto key : {"identifier", "created_at", "source", "key"})
        require(suggestion.at(key).is_string());
      require(!suggestion.at("source").get<string>().empty() &&
              !suggestion.at("key").get<string>().empty());
      require(suggestion.contains("text") != suggestion.contains("url"));
      for (auto key : {"text", "url", "reason"})
        require(!suggestion.contains(key) || suggestion.at(key).is_string());
      require(seen.insert(suggestion.at("identifier").get<string>()).second);
    }
    for (const auto &entry : doc.at("dismissed")) {
      for (auto key : {"source", "key"})
        require(entry.at(key).is_string() &&
                !entry.at(key).get<string>().empty());
    }
    return doc;
  } catch (const exception &) {
    throw SuggestionsUnreadable("Cannot read the suggestions: " + file.string());
  }
}

json Suggestions::list(size_t limit) const {
  auto rows = load().at("suggestions");
  // Stamps have whole seconds, so suggestions proposed together tie. Newest
  // appended first, then a stable sort by stamp keeps ties in that order.
  vector<json> newest(rows.rbegin(), rows.rend());
  stable_sort(newest.begin(), newest.end(), [](const json &a, const json &b) {
    return a.at("created_at").get<string>() > b.at("created_at").get<string>();
  });
  json chosen = json::array();
  for (const auto &row : newest) {
    if (chosen.size() == limit)
      break;
    json out = {{"identifier", row.at("identifier")},
                {"source", row.at("source")},
                {"created_at", row.at("created_at")}};
    if (row.contains("text"))
      out["text"] = row.at("text");
    else
      out["url"] = row.at("url");
    if (row.contains("reason"))
      out["reason"] = row.at("reason");
    chosen.push_back(std::move(out));
  }
  return chosen;
}

bool Suggestions::propose(const string &source, const string &key,
                          const json &fields, const optional<string> &reason) {
  require(!source.empty() && !key.empty());
  checkFields(fields);
  bool added = false;
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    json idea = {{"source", source}, {"key", key}};
    for (const auto &entry : doc.at("dismissed"))
      if (sameIdea(entry, idea))
        return;
    auto &rows = doc.at("suggestions");
    for (const auto &row : rows)
      if (sameIdea(row, idea))
        return;
    rows.push_back(newRow(source, key, fields, reason));
    saveStore(file, doc.dump());
    added = true;
  });
  return added;
}

bool Suggestions::seed(
    const string &source,
    const vector<pair<string, string>> &seeds) {
  require(!source.empty());
  for (const auto &[key, text] : seeds) {
    require(!key.empty());
    checkFields(json{{"text", text}});
  }
  bool written = false;
  withFileLock(file.parent_path(), [&] {
    // Checked under the lock, so a second start never seeds a store that
    // another process has just written.
    if (filesystem::exists(file))
      return;
    auto doc = load();
    auto &rows = doc.at("suggestions");
    for (const auto &[key, text] : seeds)
      rows.push_back(newRow(source, key, json{{"text", text}}, nullopt));
    saveStore(file, doc.dump());
    written = true;
  });
  return written;
}

json Suggestions::fields(const string &id) const {
  auto doc = load();
  const auto &row = findRow(doc.at("suggestions"), id);
  json out = json::object();
  if (row.contains("text"))
    out["text"] = row.at("text");
  else
    out["url"] = row.at("url");
  return out;
}

void Suggestions::remove(const string &id) {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    findRow(doc.at("suggestions"), id);
    doc["suggestions"] = without(doc.at("suggestions"), id);
    saveStore(file, doc.dump());
  });
}

void Suggestions::dismiss(const string &id) {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    const auto &suggestions = doc.at("suggestions");
    const auto &row = findRow(suggestions, id);
    json idea = {{"source", row.at("source")}, {"key", row.at("key")}};
    auto &dismissed = doc.at("dismissed");
    bool known = false;
    for (const auto &entry : dismissed)
      known = known || sameIdea(entry, idea);
    if (!known)
      dismissed.push_back(idea);
    doc["suggestions"] = without(suggestions, id);
    saveStore(file, doc.dump());
  });
}
