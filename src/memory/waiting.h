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
};

// What's still to be saved when Skink closes, for the next time it runs. Each
// AI's store has one, under that store's lock. Only words() throws: without the
// file, what waits is only lost with the process, as it always was.
class WaitingList {
  std::filesystem::path file; // empty: nothing is kept
  std::vector<Waiting> entries;
  std::mutex guard;
  void write();

public:
  void open(const std::filesystem::path &store);
  // Takes what fits from the other AIs' lists in this root that no process is
  // using, and lets go of what has waited there since before the given time.
  void gather(const std::filesystem::path &root,
              const std::function<bool(const Waiting &)> &fits,
              const std::string &since);
  std::vector<Waiting> all();
  void add(std::vector<Waiting> more);
  void update(const std::string &task, int seq, bool late, int failed);
  void remove(const std::string &task, int seq);
  void clear(const std::filesystem::path &root); // the others' too

  // Its words, or nothing if its task was deleted. Throws if the log is there
  // and can't be read, which may pass.
  static std::optional<std::string> words(const std::string &root,
                                          const Waiting &entry);
  // When the newest message or change that memory has taken in was typed, for
  // every AI. What was typed before is late. A time after now is from a clock
  // that was wrong, and counts for nothing.
  static std::string newest(const std::filesystem::path &root,
                            const std::string &now);
  static void setNewest(const std::filesystem::path &root,
                        const std::string &at, const std::string &now);
};
