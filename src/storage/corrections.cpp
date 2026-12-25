#include "corrections.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <fstream>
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
      require(item.at("memory").is_string() && item.at("tasks").is_array());
      for (const auto &task : item.at("tasks"))
        require(task.is_string());
    }
    return doc;
  } catch (const exception &) {
    return {{"version", 1}, {"items", json::array()}};
  }
}

void Corrections::move(const string &before, const string &after,
                       const string &task) const {
  constexpr size_t most = 500; // the oldest go first
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    auto &items = doc.at("items");
    json moved = {{"memory", after}, {"tasks", json::array()}};
    for (auto it = items.begin(); it != items.end();) {
      if (it->at("memory") == before) {
        moved["tasks"] = it->at("tasks");
        it = items.erase(it);
      } else {
        ++it;
      }
    }
    auto &tasks = moved["tasks"];
    if (!task.empty() && find(tasks.begin(), tasks.end(), task) == tasks.end())
      tasks.push_back(task);
    // Kept without a task too: one whose answers repeated the old words adds itself.
    items.push_back(std::move(moved));
    if (items.size() > most)
      items.erase(items.begin());
    saveStore(file, doc.dump());
  });
}

void Corrections::add(const string &memory, const string &task) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    for (auto &item : doc.at("items")) {
      auto &tasks = item.at("tasks");
      if (item.at("memory") != memory ||
          find(tasks.begin(), tasks.end(), task) != tasks.end())
        continue;
      tasks.push_back(task);
      saveStore(file, doc.dump());
    }
  });
}

vector<string> Corrections::of(const string &task) const {
  vector<string> found;
  const auto doc = load();
  for (const auto &item : doc.at("items"))
    if (const auto &tasks = item.at("tasks");
        find(tasks.begin(), tasks.end(), task) != tasks.end())
      found.push_back(item.at("memory"));
  return found;
}

void Corrections::forget(const string &task) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    size_t gone = 0;
    for (auto &item : doc.at("items")) {
      auto &tasks = item.at("tasks");
      const auto at = find(tasks.begin(), tasks.end(), task);
      if (at == tasks.end())
        continue;
      tasks.erase(at);
      ++gone;
    }
    if (gone)
      saveStore(file, doc.dump());
  });
}
