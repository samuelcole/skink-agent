#include "items.h"
#include "agent/check.h"
#include "platform/platform.h"
#include "drafts.h"
#include "store.h"
#include "tasks.h"
#include <algorithm>
#include <ctime>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <regex>
#include <set>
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

bool validState(const json &state) {
  return state == "open" || state == "done" || state == "archived";
}

// A misspelled or misplaced field is refused, not silently dropped.
void onlyFields(const json &request, initializer_list<const char *> allowed) {
  for (const auto &[key, value] : request.items())
    require(ranges::any_of(allowed, [&](auto name) { return key == name; }));
}

void setText(json &item, const json &value) {
  const auto &text = value.get_ref<const string &>();
  require(text.size() <= 4096 && text.find('\0') == string::npos &&
          text.find_first_not_of(" \t\r\n") != string::npos);
  item["text"] = text;
}

const string &webAddress(const json &value) {
  static const regex scheme("^https?://", regex::icase);
  const auto &url = value.get_ref<const string &>();
  require(url.size() <= 8192 &&
          regex_search(url, scheme) &&
          ranges::none_of(url, [](unsigned char c) { return c <= ' '; }));
  return url;
}

// Null is a page the person closed, which isn't the same as no page yet: an
// item that started from a url would otherwise open it again.
void setPage(json &item, const json &value) {
  if (value.is_null()) {
    item["page"] = nullptr;
    return;
  }
  // As a browser reads it: a backslash counts as a slash, and any number of
  // them can come before the host.
  auto page = webAddress(value);
  auto start = page.find_first_not_of("/\\", page.find(':') + 1);
  if (start != string::npos) {
    auto end = page.find_first_of("/\\?#", start);
    auto at = page.substr(start, end - start).rfind('@');
    if (at != string::npos)
      page.erase(start, at + 1);
  }
  item["page"] = std::move(page);
}

json &find(json &items, const string &id) {
  for (auto &item : items)
    if (item.at("identifier") == id)
      return item;
  throw runtime_error("No such item");
}

// Parents always come before their children (an item's parent is fixed when
// it's added), so one pass in order finds everything under the given ids.
set<string> withDescendants(const json &items, set<string> ids) {
  for (const auto &item : items)
    if (item.contains("parent") &&
        ids.contains(item.at("parent").get<string>()))
      ids.insert(item.at("identifier").get<string>());
  return ids;
}
} // namespace

void Items::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "items" / "items.json";
}

bool Items::everUsed() const { return filesystem::exists(file); }

json Items::load() const {
  try {
    if (!filesystem::exists(file))
      return {{"version", 1}, {"items", json::array()}};
    ifstream in(file, ios::binary);
    // A read cut short by an I/O error leaves JSON that doesn't parse.
    auto doc = json::parse(in);
    require(doc.at("version") == 1 && doc.at("items").is_array());
    set<string> seen, sessions;
    for (const auto &item : doc.at("items")) {
      for (auto key : {"identifier", "created_at", "updated_at"})
        require(item.at(key).is_string());
      for (auto key : {"text", "url", "sessionId", "finished_at"})
        require(!item.contains(key) || item.at(key).is_string());
      require(!item.contains("page") || item.at("page").is_null() ||
              item.at("page").is_string());
      require(!item.contains("typed") || item.at("typed").is_boolean());
      require(validState(item.at("state")));
      require(item.contains("text") || item.contains("url"));
      require(!item.contains("parent") ||
              seen.contains(item.at("parent").get<string>()));
      if (item.contains("sessionId")) {
        auto session = item.at("sessionId").get<string>();
        TaskLog::logPath("", session); // throws on a malformed key
        require(sessions.insert(session).second);
      }
      require(seen.insert(item.at("identifier").get<string>()).second);
    }
    return doc;
  } catch (const exception &) {
    throw ItemsUnreadable("Cannot read the item list: " + utf8Path(file));
  }
}

json Items::list(bool archived) const {
  auto items = load().at("items");
  set<string> away;
  for (const auto &item : items)
    if (item.at("state") == "archived")
      away.insert(item.at("identifier").get<string>());
  away = withDescendants(items, std::move(away));
  json chosen = json::array();
  for (auto &item : items)
    if (away.contains(item.at("identifier").get<string>()) == archived)
      chosen.push_back(std::move(item));
  return chosen;
}

json Items::add(const json &request) const {
  onlyFields(request, {"action", "text", "url", "parent", "typed"});
  require(request.contains("text") || request.contains("url"));
  auto stamp = now();
  json item = {{"identifier", TaskLog::mintIdentifier()},
               {"created_at", stamp},
               {"updated_at", stamp},
               {"state", "open"}};
  if (request.contains("text"))
    setText(item, request.at("text"));
  if (request.contains("url"))
    item["url"] = webAddress(request.at("url"));
  if (request.contains("typed")) {
    require(request.contains("text"));
    if (request.at("typed").get<bool>())
      item["typed"] = true;
  }
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    if (request.contains("parent")) {
      auto parent = request.at("parent").get<string>();
      find(doc.at("items"), parent);
      item["parent"] = parent;
    }
    doc.at("items").push_back(item);
    saveStore(file, doc.dump());
  });
  return item;
}

json Items::update(const json &request, bool byPerson) const {
  onlyFields(request,
             {"action", "id", "text", "url", "page", "state", "sessionId"});
  require(request.size() > 2);
  auto id = request.at("id").get<string>();
  json result;
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    auto &item = find(doc.at("items"), id);
    if (request.contains("text")) {
      setText(item, request.at("text"));
      if (!byPerson)
        item.erase("typed");
    }
    if (request.contains("url"))
      item["url"] = webAddress(request.at("url"));
    if (request.contains("page"))
      setPage(item, request.at("page"));
    if (request.contains("state")) {
      require(validState(request.at("state")));
      item["state"] = request.at("state");
      if (item.at("state") == "open")
        item.erase("finished_at");
      else if (!item.contains("finished_at"))
        item["finished_at"] = now();
    }
    if (request.contains("sessionId")) {
      auto session = request.at("sessionId").get<string>();
      for (const auto &other : doc.at("items"))
        require(other.at("identifier") == id ||
                other.value("sessionId", "") != session);
      item["sessionId"] = session;
    }
    item["updated_at"] = now();
    result = item;
    saveStore(file, doc.dump());
  });
  return result;
}

json Items::branch(const string &id) const {
  auto items = load().at("items");
  find(items, id);
  auto ids = withDescendants(items, {id});
  json chosen = json::array();
  for (auto &item : items)
    if (ids.contains(item.at("identifier").get<string>()))
      chosen.push_back(std::move(item));
  return chosen;
}

// Stage every write before touching the originals. A rename can still fail
// (for instance, a file is open on Windows). Keep the old inodes until the
// list is replaced, so undo needs no space for another copy of the data.
namespace {
struct Changes {
  struct Change {
    filesystem::path file, temp, backup;
    bool applied = false;
  };
  vector<Change> files;
  bool committed = false;

  void write(const filesystem::path &file, const string &data) {
    auto &change = files.emplace_back(Change{file, file, {}});
    change.temp += ".tmp";
    prepareStore(change.temp, data);
  }

  void erase(const filesystem::path &file) {
    if (filesystem::exists(file))
      files.push_back({file, {}, {}});
  }

  void publish() {
    for (auto &change : files) {
      if (&change != &files.back()) {
        auto backup = change.file;
        backup += ".removing";
        removeFile(backup);
        error_code error;
        filesystem::create_hard_link(change.file, backup, error);
        if (error == errc::no_space_on_device)
          throw NoSpace();
        if (error)
          throw runtime_error("Cannot back up task file");
        change.backup = std::move(backup);
      }
      if (change.temp.empty())
        removeFile(change.file);
      else
        renameFile(change.temp, change.file);
      change.applied = true;
    }
    committed = true;
  }

  ~Changes() {
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      try {
        if (!it->temp.empty() && !it->applied)
          removeFile(it->temp);
        if (!it->backup.empty()) {
          if (it->applied && !committed)
            renameFile(it->backup, it->file);
          else
            removeFile(it->backup);
        }
      } catch (...) {
        // A second filesystem failure must not prevent the other restores.
      }
    }
  }
};
} // namespace

void Removal::commit(const filesystem::path &list, const string &data) const {
  Changes changes;
  auto words = drafts.load();
  size_t gone = 0;
  for (const auto &item : branch)
    gone += words.at("items").erase(item.at("identifier").get<string>());
  if (gone)
    changes.write(drafts.file, words.dump());

  map<ChatStore *, json> next;
  for (const auto &[key, home] : chats) {
    if (home->contains(key))
      next.try_emplace(home, home->sessions).first->second.erase(key);
    changes.erase(TaskLog::logPath(root, key));
  }
  for (const auto &[home, sessions] : next)
    changes.write(home->storePath, sessions.dump());
  changes.write(list, data);
  changes.publish();
  for (auto &[home, sessions] : next)
    home->sessions.swap(sessions);
}

void Items::remove(const string &id, const Removal *removal) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    auto &items = doc.at("items");
    find(items, id);
    auto ids = withDescendants(items, {id});
    json kept = json::array(), removed = json::array();
    for (auto &item : items) {
      auto &dest = ids.contains(item.at("identifier").get<string>()) ? removed : kept;
      dest.push_back(std::move(item));
    }
    // Another writer could have changed the branch during provider checks.
    if (removal)
      require(removed == removal->branch);
    items = std::move(kept);
    if (removal)
      removal->commit(file, doc.dump());
    else
      saveStore(file, doc.dump());
  });
}
