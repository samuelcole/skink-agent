#pragma once
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// A typed message that isn't in memory yet. Never its words, which nobody has
// looked for passwords in: they're in the task's own log, on the line that
// seq and logged name.
struct Waiting {
  std::string task;
  int seq = 0;
  std::string logged; // that line's own time: a lost line's number is used again
  std::string at;     // when it was typed, in UTC, to the millisecond
  std::string ai;     // the one it went to, as Provider::who() says
  bool late = false;  // see Session::MemoryWork
  int failed = 0;
  std::string id; // the memory service saves what has the same one only once
  // Tried again after a failed answer. Memory may have had it since the first
  // time, and the person may have had it forgotten.
  bool again = false;
};

// What's still to be saved when Skink closes, for the next time it runs. Each
// AI's store has one, under that store's lock. Only words() throws: without the
// file, what waits is only lost with the process, as it always was.
class WaitingList {
  std::filesystem::path file;
  bool blocked = false; // unreadable, may be removed but not replaced
  std::vector<Waiting> entries;
  std::mutex guard;
  bool write(); // false: still only in entries, not on disk

public:
  bool open(const std::filesystem::path &store); // false: lost or unreadable entries
  // Takes what fits from the other AIs' lists in this root that no process is
  // using, and lets go of what has waited there since before the given time.
  // Returns whether any message expired.
  bool gather(const std::filesystem::path &root,
              const std::function<bool(const Waiting &)> &fits,
              const std::string &since);
  std::vector<Waiting> all();
  bool add(std::vector<Waiting> more); // false: couldn't be saved here
  void update(const std::string &task, int seq, bool late, int failed);
  bool remove(const std::string &task, int seq);
  bool clear(const std::filesystem::path &root); // the others' too

  // The time of what the memory service is being asked to take in, on disk
  // until its answer is known. If this agent is killed first, it counts as
  // taken in: here once it starts again, for other AIs at once.
  void taking(const std::string &at);
  void took();
  std::string leftTaking() const; // by the last run, or empty
  std::vector<std::string> othersTaking(const std::filesystem::path &root) const;

  // Its words, or nothing if its task was deleted. Empty if there's nothing to
  // remember: the person stopped it, or its answer failed. Throws if the log is
  // there and can't be read, which may pass.
  static std::optional<std::string> words(const std::string &root,
                                          const Waiting &entry);
  // Runs this while no other agent runs one in this root, waiting up to a
  // second. Throws if it couldn't.
  static void inTurn(const std::filesystem::path &root,
                     const std::function<void()> &critical);
  // When the newest message or change that memory has taken in was typed, for
  // every AI. What was typed before is late. One after now, from a clock that
  // was wrong, is replaced by the next.
  static std::string newest(const std::filesystem::path &root);
  static bool setNewest(const std::filesystem::path &root,
                        const std::string &at, const std::string &now);
};
