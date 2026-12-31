#include "items.h"
#include "agent/check.h"
#include "platform/platform.h"
#include "drafts.h"
#include "store.h"
#include "tasks.h"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <regex>
#include <set>
#include <thread>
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

namespace {
// Only these relative store paths may be moved into or out of the journal.
filesystem::path original(const filesystem::path &backup) {
  auto name = utf8Path(backup.filename());
  static const regex valid(
      R"((items\+drafts\.json|((codex|gateways\+[0-9a-f]{64})\+)?chats\.json|tasks\+[A-Za-z0-9._-]{1,128}\.jsonl))");
  require(regex_match(name, valid) && name.find("..") == string::npos);
  replace(name.begin(), name.end(), '+', '/');
  auto root = backup.parent_path().parent_path().parent_path();
  auto path = root / nativePath(name);
  for (auto parent = path.parent_path(); parent != root; parent = parent.parent_path())
    require(filesystem::is_directory(filesystem::symlink_status(parent)));
  return path;
}

// The staged list is also the transaction marker. While it exists the old
// list is still live; once renamed into place only cleanup remains. A second
// interruption can repeat either operation on the files still in the folder.
void recover(const filesystem::path &folder) {
  if (!filesystem::exists(folder))
    return;
  require(filesystem::is_directory(filesystem::symlink_status(folder)));
  const auto list = folder / "list";
  bool undo = filesystem::exists(list);
  vector<filesystem::path> backups, staged;
  for (const auto &entry : filesystem::directory_iterator(folder)) {
    require(filesystem::is_regular_file(entry.symlink_status()));
    if (entry.path() == list)
      continue;
    static const regex temp("new-[0-9]+");
    if (regex_match(utf8Path(entry.path().filename()), temp))
      staged.push_back(entry.path());
    else {
      original(entry.path());
      backups.push_back(entry.path());
    }
  }
  for (const auto &file : staged)
    removeFile(file);
  for (const auto &backup : backups) {
    if (undo) {
      if (Removal::checkpoint)
        Removal::checkpoint("undo");
      renameFile(backup, original(backup));
    } else {
      removeFile(backup);
      if (Removal::checkpoint)
        Removal::checkpoint("cleanup");
    }
  }
  if (undo)
    removeFile(list);
  removeFile(folder);
}
} // namespace

void Items::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "items" / "items.json";
  recoverPending(kLongestWait);
}

bool Items::removalPending() const {
  return filesystem::exists(file.parent_path() / "removing");
}

void Items::recoverPending(chrono::steady_clock::duration longest) const {
  const auto directory = file.parent_path();
  const auto start = chrono::steady_clock::now();
  while (removalPending()) {
    if (Removal::checkpoint)
      Removal::checkpoint("unfinished");
    if (!withFileLock(directory, [&] { recover(directory / "removing"); }, false)) {
      if (chrono::steady_clock::now() - start >= longest)
        throw Held();
      this_thread::sleep_for(chrono::milliseconds(5));
    }
  }
}

void Items::locked(const function<void()> &operation) const {
  // A local archive reader yields between logs. Only a failed OS lock
  // attempt spends the reader's grace, not the time a local read takes.
  gate->reader = true;
  unique_lock local(gate->local);
  gate->reader = false;
  const auto directory = file.parent_path();
  const auto until = chrono::steady_clock::now() + gate->grace;
  do {
    if (tryFileLock(directory, [&] {
          gate->grace = chrono::milliseconds(50);
          recover(directory / "removing");
          operation();
        }))
      return;
    if (chrono::steady_clock::now() >= until)
      break;
    this_thread::sleep_for(chrono::milliseconds(5));
  } while (true);
  // A burst of requests before Stop pays the timeout just once.
  gate->grace = chrono::milliseconds(0);
  throw ItemsUnreadable("Another process has the list");
}

void Items::readForTurn(const atomic_bool &stop, const function<void()> &operation) const {
  const auto directory = file.parent_path();
  const auto until = chrono::steady_clock::now() + kLongestWait;
  while (!stop && chrono::steady_clock::now() < until) {
    if (!gate->reader) {
      unique_lock local(gate->local, try_to_lock);
      if (local && !gate->reader && tryFileLock(directory, [&] {
            recover(directory / "removing");
            operation();
          }))
        return;
    }
    this_thread::sleep_for(chrono::milliseconds(5));
  }
  throw Held();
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

set<string> Items::identifiersLocked() const {
  auto doc = load();
  set<string> ids;
  for (const auto &row : doc.at("items"))
    ids.insert(row.at("identifier").get<string>());
  return ids;
}

json Items::add(const json &request) const {
  json item;
  locked([&] { item = addLocked(request, TaskLog::mintIdentifier()); });
  return item;
}

json Items::addLocked(const json &request, const string &identifier) const {
  onlyFields(request, {"action", "text", "url", "parent", "typed"});
  require(request.contains("text") || request.contains("url"));
  auto stamp = now();
  json item = {{"identifier", identifier},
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
  auto doc = load();
  if (request.contains("parent")) {
    auto parent = request.at("parent").get<string>();
    find(doc.at("items"), parent);
    item["parent"] = parent;
  }
  doc.at("items").push_back(item);
  saveStore(file, doc.dump());
  return item;
}

json Items::updateLocked(const json &request, bool byPerson) const {
  onlyFields(request,
             {"action", "id", "text", "url", "page", "state", "sessionId"});
  require(request.size() > 2);
  auto id = request.at("id").get<string>();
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
  saveStore(file, doc.dump());
  return std::move(item);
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

// Stage and flush every write before touching the originals. Publication
// and rollback use only renames, not a second round of writes on a full disk.
namespace {
struct Changes {
  struct Change {
    filesystem::path file, temp;
  };
  vector<Change> files;
  filesystem::path folder;

  explicit Changes(const filesystem::path &list)
      : folder(list.parent_path() / "removing") {
    error_code error;
    bool created = filesystem::create_directory(folder, error);
    if (error == errc::no_space_on_device)
      throw NoSpace();
    require(created);
  }

  void write(const filesystem::path &file, const string &data) {
    // Reclaim any stale temporary from an earlier single-file save.
    auto stale = file;
    stale += ".tmp";
    removeFile(stale);
    auto staged = folder / ("new-" + to_string(files.size()));
    prepareStore(staged, data);
    if (Removal::checkpoint)
      Removal::checkpoint("staging");
    files.push_back({file, staged});
  }

  void erase(const filesystem::path &file) {
    if (filesystem::exists(file))
      files.push_back({file, {}});
  }

  void publish() {
    auto list = std::move(files.back());
    files.pop_back();
    auto marker = folder / "list";
    try {
      renameFile(list.temp, marker);
      if (Removal::checkpoint)
        Removal::checkpoint("staged");
      for (auto &change : files) {
        auto root = folder.parent_path().parent_path();
        auto name = change.file.lexically_relative(root).generic_string();
        replace(name.begin(), name.end(), '/', '+');
        auto backup = folder / name;
        require(original(backup) == change.file);
        require(filesystem::is_regular_file(filesystem::symlink_status(change.file)));
        renameFile(change.file, backup);
        if (Removal::checkpoint)
          Removal::checkpoint("renaming");
        if (!change.temp.empty())
          renameFile(change.temp, change.file);
      }
      if (Removal::checkpoint)
        Removal::checkpoint("before");
      renameFile(marker, list.file);
    } catch (...) {
      recover(folder);
      throw;
    }
    if (Removal::checkpoint)
      Removal::checkpoint("after");
  }

  ~Changes() {
    try {
      recover(folder);
    } catch (...) {
      // Keep the marker and remaining files for recovery on restart.
    }
  }
};
} // namespace

void Removal::commit(const filesystem::path &list, const string &data) const {
  // Other tasks can be saving to the same stores. What they save between the
  // copy made here and its publication would be lost with the old file.
  set<ChatStore *> homes;
  for (const auto &[key, home] : chats)
    homes.insert(home);
  vector<unique_lock<recursive_mutex>> held;
  for (auto *home : homes)
    held.emplace_back(home->guard);
  try {
    publish(list, data);
  } catch (...) {
    if (filesystem::exists(list.parent_path() / "removing"))
      for (auto *home : homes)
        home->interrupted = true;
    throw;
  }
}

void Removal::publish(const filesystem::path &list, const string &data) const {
  Changes changes(list);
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
  }
  for (const auto &[home, sessions] : next)
    changes.write(home->storePath, sessions.dump());
  for (const auto &[key, home] : chats)
    changes.erase(TaskLog::logPath(root, key));
  changes.write(list, data);
  changes.publish();
  for (auto &[home, sessions] : next)
    home->sessions.swap(sessions);
}

void Items::removeLocked(const string &id, const Removal &removal) const {
  auto doc = load();
  auto &items = doc.at("items");
  find(items, id);
  auto ids = withDescendants(items, {id});
  json kept = json::array();
  for (auto &item : items)
    if (!ids.contains(item.at("identifier").get<string>()))
      kept.push_back(std::move(item));
  items = std::move(kept);
  removal.commit(file, doc.dump());
}
