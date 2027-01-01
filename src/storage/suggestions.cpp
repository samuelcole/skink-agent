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
// Skink's own suggestions, written in advance.
constexpr const char *FIRST_DAY = "first_day";
// How many decisions are kept. Older ones say little about now.
constexpr size_t DECISION_LIMIT = 200;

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

// Puts on record that a suggestion was picked or cleared. Its words are kept
// only when they're known to hold no password or card number: Skink's own, or
// marked checked by whoever proposed them, who must have asked a model.
void record(json &doc, const json &row, const char *outcome) {
  json entry = {
      {"source", row.at("source")}, {"outcome", outcome}, {"at", now()}};
  if (row.at("source") == FIRST_DAY || row.value("checked", false))
    for (auto key : {"text", "url"})
      if (row.contains(key))
        entry[key] = row.at(key);
  auto &decided = doc["decided"]; // a file from before this has none
  decided.push_back(std::move(entry));
  while (decided.size() > DECISION_LIMIT)
    decided.erase(decided.begin());
}

// A new suggestion row, its text or url checked by the caller.
json newRow(const string &source, const string &key, const json &fields) {
  json row = {{"identifier", TaskLog::mintIdentifier()},
              {"source", source},
              {"key", key},
              {"created_at", now()}};
  if (fields.contains("text"))
    row["text"] = fields.at("text");
  else
    row["url"] = fields.at("url");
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
      require(!suggestion.contains("checked") ||
              suggestion.at("checked").is_boolean());
      static const regex uuid7("[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}");
      const auto &id = suggestion.at("identifier").get_ref<const string &>();
      require(regex_match(id, uuid7) && seen.insert(id).second);
    }
    for (const auto &entry : doc.at("dismissed")) {
      for (auto key : {"source", "key"})
        require(entry.at(key).is_string() &&
                !entry.at(key).get<string>().empty());
    }
    if (doc.contains("decided")) {
      require(doc.at("decided").is_array());
      for (const auto &entry : doc.at("decided")) {
        // A later version may know other outcomes. One it wrote is kept as it
        // is, rather than making every suggestion unreadable here.
        for (auto key : {"source", "at", "outcome"})
          require(entry.at(key).is_string());
        for (auto key : {"text", "url"})
          require(!entry.contains(key) || entry.at(key).is_string());
      }
    }
    return doc;
  } catch (const exception &) {
    throw SuggestionsUnreadable("Cannot read the suggestions: " + utf8Path(file));
  }
}

json Suggestions::list(size_t limit, const set<string> &items) const {
  auto rows = load().at("suggestions");
  // Stamps have whole seconds, so suggestions proposed together tie. Newest
  // appended first, then a stable sort by stamp keeps ties in that order.
  vector<json> newest(rows.rbegin(), rows.rend());
  stable_sort(newest.begin(), newest.end(), [](const json &a, const json &b) {
    return a.at("created_at").get<string>() > b.at("created_at").get<string>();
  });
  json chosen = json::array();
  for (const auto &row : newest) {
    const auto &id = row.at("identifier").get_ref<const string &>();
    if (items.contains(id)) {
      pick(id); // finish a pick interrupted after the item was saved
      continue;
    }
    if (chosen.size() == limit)
      continue;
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

bool Suggestions::seed(
    const string &source,
    const vector<pair<string, string>> &seeds) {
  require(!source.empty());
  for (const auto &[key, text] : seeds) {
    require(!key.empty());
    checkFields(json{{"text", text}});
  }
  if (filesystem::exists(file))
    return false;
  auto doc = load();
  auto &rows = doc.at("suggestions");
  for (const auto &[key, text] : seeds)
    rows.push_back(newRow(source, key, json{{"text", text}}));
  saveStore(file, doc.dump());
  return true;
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

void Suggestions::pick(const string &id) const {
  auto doc = load();
  record(doc, findRow(doc.at("suggestions"), id), "picked");
  doc["suggestions"] = without(doc.at("suggestions"), id);
  try {
    saveStore(file, doc.dump());
  } catch (const exception &) {
    // The item is committed. Its identifier suppresses this suggestion
    // until a later read can finish recording the pick.
  }
}

void Suggestions::dismiss(const string &id) {
  auto doc = load();
  const json row = findRow(doc.at("suggestions"), id);
  record(doc, row, "cleared");
  json idea = {{"source", row.at("source")}, {"key", row.at("key")}};
  auto &dismissed = doc.at("dismissed");
  bool known = false;
  for (const auto &entry : dismissed)
    known = known || sameIdea(entry, idea);
  if (!known)
    dismissed.push_back(idea);
  doc["suggestions"] = without(doc.at("suggestions"), id);
  saveStore(file, doc.dump());
}
