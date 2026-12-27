#pragma once

#include "platform/platform.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#ifndef _WIN32
#include <sys/stat.h>
#endif

// Only a pending user turn gets a file. The service can fill an existing
// one but never creates it, even if deletion races the end of a retain.
namespace replays {
namespace fs = std::filesystem;
inline bool taskId(const std::string &task) {
  static const std::regex valid("[A-Za-z0-9_-]{1,128}");
  return std::regex_match(task, valid);
}
inline std::string name(std::string at) {
  static const std::regex valid("[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3}Z");
  if (!std::regex_match(at, valid))
    throw std::runtime_error("Invalid memory time");
  std::replace(at.begin(), at.end(), ':', '-');
  return at;
}
inline bool folder(const fs::path &path, bool create = false) {
  if (create && !fs::exists(fs::symlink_status(path))) {
#ifndef _WIN32
    ::mkdir(path.c_str(), 0700);
#else
    fs::create_directory(path);
#endif
  }
  return fs::is_directory(fs::symlink_status(path));
}
inline fs::path directory(const fs::path &root, const std::string &task, bool create = false) {
  const auto memory = root / "memory", receipts = memory / "replays";
  if (!taskId(task) || !folder(memory) || !folder(receipts, create) || !folder(receipts / task, create))
    throw std::runtime_error("Memory receipt unavailable");
  return receipts / task;
}
inline bool logged(const fs::path &root, const std::string &task) {
  return taskId(task) && folder(root / "tasks") &&
         fs::is_regular_file(fs::symlink_status(root / "tasks" / (task + ".jsonl")));
}
inline bool prepare(const fs::path &root, const std::string &task, const std::string &at) {
  try {
    if (!logged(root, task))
      return false;
    const auto dir = directory(root, task, true), file = dir / name(at);
    if (!fs::exists(fs::symlink_status(file)))
      saveStore(file, "");
    if (!logged(root, task)) {
      fs::remove(file);
      fs::remove(dir);
      return false;
    }
    return fs::is_regular_file(fs::symlink_status(file)) && fs::hard_link_count(file) == 1;
  } catch (...) {
    return false;
  }
}
inline bool applied(const fs::path &root, const std::string &task, const std::string &at) {
  try {
    const auto file = directory(root, task) / name(at);
    if (fs::is_regular_file(fs::symlink_status(file)) && fs::hard_link_count(file) == 1) {
      const int state = std::ifstream(file, std::ios::binary).get();
      return state == 'C' || state == 'P';
    }
  } catch (...) {}
  return false;
}
inline void erase(const fs::path &root, const std::string &task, const std::string &at = {}) {
  try {
    const auto dir = directory(root, task);
    if (at.empty())
      fs::remove_all(dir);
    else {
      fs::remove(dir / name(at));
      if (fs::is_empty(dir))
        fs::remove(dir);
    }
  } catch (...) {} // Retry at startup. Never veto deletion of the task.
}
inline void clean(const fs::path &root, const std::string &since) {
  try {
    const auto memory = root / "memory", receipts = memory / "replays";
    if (!folder(memory) || !folder(receipts))
      return;
    const auto cutoff = name(since);
    for (const auto &dir : fs::directory_iterator(receipts)) {
      const auto task = dir.path().filename().string();
      if (!taskId(task) || !folder(dir.path()))
        continue;
      if (!logged(root, task)) {
        erase(root, task);
        continue;
      }
      for (const auto &file : fs::directory_iterator(dir))
        if (file.path().filename().string() < cutoff)
          fs::remove(file);
      if (fs::is_empty(dir))
        fs::remove(dir);
    }
  } catch (...) {}
}
} // namespace replays
