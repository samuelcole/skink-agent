#include "corrections.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <fstream>
#include <set>
using namespace std;
using json = nlohmann::json;

void Corrections::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "memory-corrections.json";
}

json Corrections::load() const {
  try {
    ifstream in(file, ios::binary);
    auto doc = json::parse(in);
    require(doc.at("version") == 1);
    for (const auto &item : doc.at("items")) {
      require(item.at("memory").is_string() && item.at("at").is_string() &&
              item.at("below").is_string() && item.at("missed").is_boolean() &&
              item.at("gone").is_boolean() && item.at("tasks").is_array());
      for (const auto &task : item.at("tasks"))
        require(task.is_string());
    }
    return doc;
  } catch (const exception &) {
    return {{"version", 1}, {"items", json::array()}};
  }
}

void Corrections::move(const string &before, const string &after,
                       const string &at, const vector<string> &tasks) const {
  constexpr size_t most = 500; // the oldest go first
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    auto &items = doc.at("items");
    set<string> all(tasks.begin(), tasks.end());
    for (auto it = items.begin(); it != items.end();) {
      if (it->at("memory") != before) {
        ++it;
        continue;
      }
      for (const auto &task : it->at("tasks"))
        all.insert(task.get<string>());
      it = items.erase(it);
    }
    if (!all.empty())
      items.push_back(
          {{"memory", after}, {"at", at}, {"below", ""}, {"missed", false}, {"gone", false}, {"tasks", all}});
    if (items.size() > most)
      items.erase(items.begin());
    saveStore(file, doc.dump());
  });
}

vector<Corrections::Corrected> Corrections::of(const string &task) const {
  vector<Corrected> found;
  const auto doc = load();
  for (const auto &item : doc.at("items"))
    if (const auto &tasks = item.at("tasks");
        !item.at("gone").get<bool>() &&
        find(tasks.begin(), tasks.end(), task) != tasks.end())
      found.insert(found.begin(),
                   {item.at("memory"), item.at("at"), item.at("below")});
  return found;
}

void Corrections::place(const string &memory, const string &below) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    for (auto &item : doc.at("items"))
      if (item.at("memory") == memory && item.at("below") != below) {
        item["below"] = below;
        saveStore(file, doc.dump());
        return;
      }
  });
}

void Corrections::missed(const string &memory) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    for (auto &item : doc.at("items"))
      if (item.at("memory") == memory) {
        item["gone"] = item.at("missed").get<bool>() || item.at("below") == "";
        item["missed"] = true;
        item["below"] = "";
        saveStore(file, doc.dump());
        return;
      }
  });
}

void Corrections::back(const string &memory) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    for (auto &item : doc.at("items"))
      if (item.at("memory") == memory &&
          (item.at("gone").get<bool>() || item.at("missed").get<bool>())) {
        item["gone"] = item["missed"] = false;
        saveStore(file, doc.dump());
        return;
      }
  });
}

void Corrections::forget(const string &task) const {
  try {
    withFileLock(file.parent_path(), [&] {
      auto doc = load();
      auto &items = doc.at("items");
      bool changed = false;
      for (auto it = items.begin(); it != items.end();) {
        auto &tasks = it->at("tasks");
        if (const auto at = find(tasks.begin(), tasks.end(), task);
            at != tasks.end()) {
          tasks.erase(at);
          changed = true;
        }
        it = tasks.empty() ? items.erase(it) : it + 1;
      }
      if (changed)
        saveStore(file, doc.dump());
    });
  } catch (...) { // an id of a task that's gone tells nobody anything
  }
}
