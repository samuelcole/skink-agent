#include "memory/waiting.h"
#include "platform/platform.h"
#include "storage/tasks.h"
#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <regex>
#include <stdexcept>
#include <thread>

using namespace std;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {
const char *const kName = "memory-waiting.json";
const char *const kTaking = "memory-taking";

bool isTime(const string &at) {
  static const regex time(
      "[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3}Z");
  return regex_match(at, time);
}

bool isId(const string &id) {
  return id.size() == 32 &&
         id.find_first_not_of("0123456789abcdef") == string::npos;
}

bool same(const Waiting &entry, const string &task, int seq) {
  return entry.task == task && entry.seq == seq;
}

// What can be read of it. A damaged one never keeps Skink from starting.
vector<Waiting> read(const fs::path &file, bool &damaged, bool &unreadable) {
  vector<Waiting> found;
  try {
    ifstream in(file, ios::binary);
    if (!in) {
      error_code error;
      unreadable = fs::exists(file, error) || error;
      return found;
    }
    const auto saved = json::parse(in);
    if (!saved.at("waiting").is_array()) {
      damaged = true;
      return found;
    }
    for (const auto &item : saved.at("waiting"))
      try {
        Waiting entry{item.at("task"), item.at("seq"),  item.at("logged"),
                      item.at("at"),   item.at("ai"),   item.at("late"),
                      item.at("failed"), item.at("id"),
                      item.value("again", false)};
        if (entry.seq > 0 && isTime(entry.at) && isId(entry.id) &&
            none_of(found.begin(), found.end(), [&](const auto &other) {
              return same(other, entry.task, entry.seq);
            }))
          found.push_back(std::move(entry));
        else
          damaged = true;
      } catch (const json::exception &) {
        damaged = true;
      }
  } catch (const json::exception &) {
    damaged = true;
  } catch (const ios_base::failure &) {
    unreadable = true;
  }
  return found;
}

void save(const fs::path &file, const vector<Waiting> &entries) {
  if (entries.empty())
    return removeFile(file);
  auto items = json::array();
  for (const auto &entry : entries) {
    items.push_back({{"task", entry.task},
                     {"seq", entry.seq},
                     {"logged", entry.logged},
                     {"at", entry.at},
                     {"ai", entry.ai},
                     {"late", entry.late},
                     {"failed", entry.failed},
                     {"id", entry.id}});
    if (entry.again)
      items.back()["again"] = true;
  }
  saveStore(file, json{{"waiting", std::move(items)}}.dump());
}

string timeIn(const fs::path &file) {
  ifstream in(file);
  string at;
  return getline(in, at) && isTime(at) ? at : "";
}

// The stores in this root that have this file, but for this one. `sure`: false if
// there may be more, in a folder that can't be read.
vector<fs::path> others(const fs::path &root, const fs::path &own, bool &sure,
                        const char *name = kName) {
  const auto missing = [](const error_code &error) {
    return error == errc::no_such_file_or_directory;
  };
  vector<fs::path> stores{root, root / "codex"};
  error_code error;
  for (fs::directory_iterator each(root / "gateways", error), end;
       !error && each != end; each.increment(error))
    stores.push_back(each->path());
  sure = !error || missing(error);
  erase_if(stores, [&](const auto &store) {
    error_code unknown, ignored;
    const auto status = fs::symlink_status(store / name, unknown);
    if (unknown && !missing(unknown) && unknown != errc::not_a_directory)
      sure = false;
    return !fs::is_regular_file(status) ||
           fs::equivalent(store / name, own, ignored);
  });
  return stores;
}
} // namespace

bool WaitingList::write() {
  if (file.empty() || blocked)
    return false; // open refused to replace an unreadable list
  try {
    save(file, entries);
    return true;
  } catch (const exception &) {
    return false;
  }
}

bool WaitingList::open(const fs::path &store) {
  lock_guard lock(guard);
  file = store / kName;
  bool damaged = false, unreadable = false;
  entries = read(file, damaged, unreadable);
  blocked = unreadable;
  return !damaged && !unreadable;
}

bool WaitingList::gather(const fs::path &root,
                         const function<bool(const Waiting &)> &fits,
                         const string &since) {
  bool expired = false;
  const auto leaves = [&](const Waiting &entry) {
    return fits(entry) || entry.at < since;
  };
  bool sure;
  for (const auto &store : others(root, file, sure)) {
    const auto path = store / kName;
    // Without the lock first: most of the time there's nothing to take.
    bool damaged = false, unreadable = false;
    const auto seen = read(path, damaged, unreadable);
    if (none_of(seen.begin(), seen.end(), leaves))
      continue;
    try {
      withStoreLock(store, [&] {
        auto left = read(path, damaged, unreadable);
        if (unreadable || damaged || blocked || file.empty())
          return; // only its own agent may repair a damaged list
        vector<Waiting> taken;
        if (erase_if(left, [&](const auto &entry) { return entry.at < since; }))
          expired = true;
        copy_if(left.begin(), left.end(), back_inserter(taken), fits);
        // Here first. Ended in between, it's in both, and with the same ID.
        // If this store couldn't save them, leave them where they still are
        // on disk rather than drop them from both: taken is only in memory.
        const bool saved = taken.empty() || add(std::move(taken));
        if (saved)
          erase_if(left, fits);
        save(path, left);
      });
    } catch (const exception &) {
      // Its own AI is at work on it, or it can't be written.
    }
  }
  lock_guard lock(guard);
  if (erase_if(entries, [&](const auto &entry) { return entry.at < since; })) {
    expired = true;
    write();
  }
  return expired;
}

vector<Waiting> WaitingList::all() {
  lock_guard lock(guard);
  return entries;
}

bool WaitingList::add(vector<Waiting> more) {
  lock_guard lock(guard);
  erase_if(more, [&](const auto &entry) {
    return any_of(entries.begin(), entries.end(), [&](const auto &other) {
      return same(other, entry.task, entry.seq);
    });
  });
  if (more.empty())
    return true;
  const auto before = entries.size();
  move(more.begin(), more.end(), back_inserter(entries));
  if (write())
    return true;
  // A transfer that failed still belongs to the original store. Don't
  // process it here as well when this agent starts its memory worker.
  entries.resize(before);
  return false;
}

void WaitingList::update(const string &task, int seq, bool late, int failed) {
  lock_guard lock(guard);
  for (auto &entry : entries)
    if (same(entry, task, seq) &&
        (entry.late != late || entry.failed != failed)) {
      entry.late = late;
      entry.failed = failed;
      write();
    }
}

bool WaitingList::remove(const string &task, int seq) {
  lock_guard lock(guard);
  if (erase_if(entries,
               [&](const auto &entry) { return same(entry, task, seq); }))
    return write();
  return true;
}

bool WaitingList::clear(const fs::path &root) {
  bool cleared = true;
  for (const auto &store : others(root, file, cleared))
    try {
      withStoreLock(store, [&] { removeFile(store / kName); });
    } catch (const exception &) {
      cleared = false;
    }
  lock_guard lock(guard);
  entries.clear();
  try {
    removeFile(file);
    blocked = false;
  } catch (const exception &) {
    return false;
  }
  return cleared;
}

optional<string> WaitingList::words(const string &root, const Waiting &entry) {
  fs::path log;
  try {
    log = TaskLog::logPath(root, entry.task);
  } catch (const exception &) {
    return nullopt; // no task is called that
  }
  if (!fs::exists(log))
    return nullopt;
  if (!ifstream(log))
    throw runtime_error("Cannot read a task log");
  optional<string> words;
  for (const auto &event : TaskLog::readEventsFor(root, entry.task)) {
    if (words) {
      const auto type = eventField<string>(event, "type", "");
      if (type == "turn_end")
        return eventField(event, "notRemembered", false) ? "" : words;
      if (type == "turn_start")
        break;
    }
    if (eventField(event, "seq", 0) == entry.seq &&
        eventField<string>(event, "type", "") == "turn_start" &&
        eventField<string>(event, "at", "") == entry.logged &&
        eventField<string>(event, "provider", "") == entry.ai)
      if (auto said = eventField<string>(event, "question", ""); !said.empty())
        words = std::move(said);
  }
  return words;
}

void WaitingList::inTurn(const fs::path &root,
                         const function<void()> &critical) {
  const auto lock = root / "memory-order"; // a folder, for its lock file
  fs::create_directories(lock);
  bool ran = false;
  for (int tries = 0; !ran; ++tries)
    try {
      withStoreLock(lock, [&] {
        ran = true;
        critical();
      });
    } catch (const StoreInUse &) {
      if (ran || tries == 200)
        throw;
      this_thread::sleep_for(chrono::milliseconds(5));
    }
}

void WaitingList::taking(const string &at) {
  if (file.empty())
    return;
  try {
    saveStore(file.parent_path() / kTaking, at + "\n");
  } catch (const exception &) {
    // Then only a kill at the wrong moment goes unnoticed.
  }
}

void WaitingList::took() {
  if (file.empty())
    return;
  try {
    removeFile(file.parent_path() / kTaking);
  } catch (const exception &) {
  }
}

string WaitingList::leftTaking() const {
  return file.empty() ? "" : timeIn(file.parent_path() / kTaking);
}

vector<string> WaitingList::othersTaking(const fs::path &root) const {
  vector<string> times;
  bool sure;
  for (const auto &store : others(root, file.parent_path() / kTaking, sure, kTaking))
    if (auto at = timeIn(store / kTaking); !at.empty())
      times.push_back(std::move(at));
  return times;
}

string WaitingList::newest(const fs::path &root) {
  string latest;
  for (const auto name : {"memory-newest", "memory-newest-fallback"}) {
    latest = max(latest, timeIn(root / name));
  }
  return latest;
}

bool WaitingList::setNewest(const fs::path &root, const string &at,
                            const string &now) {
  try {
    const auto was = newest(root);
    if (at <= was && was <= now)
      return true;
    saveStore(root / "memory-newest", at + "\n");
    if (was > now)
      removeFile(root / "memory-newest-fallback");
    return true;
  } catch (const exception &) {
    // Keep the ordering boundary even if the marker itself can't be replaced.
    try {
      saveStore(root / "memory-newest-fallback", at + "\n");
    } catch (const exception &) {
    }
    return false;
  }
}
