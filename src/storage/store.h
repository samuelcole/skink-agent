#pragma once
#include "items.h"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

// No diagnostic input comes from a turn except these closed sets.
enum class TurnError {
  unknown, memory, modelMissing, context, refused, signedOut, http, emptyReply,
  noSpace, jsonError, system, runtime, logic, allocation
};
enum class TurnStage { worker, start, prepare, catalog, completion, tool, save, reply };
void diagnoseTurn(const std::string &root, TurnError kind, TurnStage stage) noexcept;

// Tasks run side by side and share it, so it locks itself. A change is on disk
// before it returns.
class ChatStore {
  using json = nlohmann::json;
  mutable std::recursive_mutex guard;
  std::filesystem::path storePath;
  json sessions = json::object();
  std::uint64_t sequence = 0;
  Items journal;
  // A removal's undo is unfinished, so this file isn't the one to keep yet.
  std::atomic_bool interrupted{false};
  std::unique_lock<std::recursive_mutex> forChange();
  void persist(json next);
  void load(const std::filesystem::path &directory);
  friend struct Removal;

public:
  // longest: how long to wait for another process that has the list, if a
  // removal there wasn't finished.
  void open(const char *dir, const Items &items,
            std::chrono::steady_clock::duration longest =
                std::chrono::steady_clock::duration::max());
  // Before a change that's worth waiting for: one made while another process
  // has the list could fail. Call with none of a turn's locks.
  bool mustWait() const { return interrupted && journal.removalPending(); }
  void waitForList(const std::atomic_bool &stop) const;
  json info(const std::string &key, const json &defaults) const;
  json list(const json &p, const json &defaults) const;
  // Marks a session as having started its first turn (idempotent and
  // cheap after the first call): a flag in chats.json itself, so
  // emptyEntries below never has to open a task log to find out.
  void markStarted(const std::string &key);
  // info() for every started session with no committed turn yet
  // (optionally matching cwd): a first turn that's begun but not yet
  // committed still belongs in a session list. Never filtered by a
  // search query: an uncommitted session has no transcript text to match
  // one.
  json emptyEntries(const json &p, const json &defaults) const;
  // Reserves and persists the next session key, without yet adding any
  // entry for it to chats.json: see insert() below.
  std::string mintKey(const std::string &providerId);
  // Adds the session entry for a key already minted by mintKey(), once
  // whatever must exist before this session does (the task log) has
  // actually been created: see session.cpp's openChat.
  void insert(const std::string &key, const std::string &providerId,
             const std::string &cwd);
  std::string create(const std::string &providerId, const std::string &cwd);
  json turns(const std::string &key, const std::string &cwd) const;
  static std::string receipt(std::string action);
  void importControls(const std::string &key, const json &items);
  void rename(const std::string &key, const std::string &title);
  bool contains(const std::string &key) const {
    std::lock_guard lock(guard);
    return sessions.contains(key);
  }
  void erase(const std::string &key);
  void commit(const std::string &sid, const std::string &question,
              const std::string &answer, bool recalled = false,
              const std::string &ending = "",
              const std::vector<std::string> &recalledIds = {});
  // The memories a chat's answers can repeat. Empty if it isn't here.
  std::vector<std::string> recalledIds(const std::string &key) const;
  static std::vector<std::string> recalledIn(const json &turn);
  // The ending commit() saved with the turn that came after `prior` others, if
  // that is the newest one and asked this question (any, if empty). Empty if
  // it has none. Reads the file without opening the store, so it takes no lock.
  static std::string ending(const std::filesystem::path &directory,
                            const std::string &key, std::size_t prior,
                            const std::string &question);
};
