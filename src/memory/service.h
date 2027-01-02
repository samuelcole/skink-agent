#pragma once
#include "providers/codex/cli.h"
#include "providers/provider.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <thread>

// Only this call ended. The service goes on.
struct CallStopped : std::runtime_error {
  // Whether the AI had answered a question of this call's. If not, a save
  // stored nothing. If so, the service may still store it.
  bool judged;
  explicit CallStopped(bool judged = false)
      : runtime_error("stopped"), judged(judged) {}
};
struct CallLate : std::runtime_error {
  CallLate() : runtime_error("no answer in time") {}
};
// The service had ended before this call was sent, so another can do it.
struct CallUnsent : std::runtime_error {
  CallUnsent() : runtime_error("the memory service has ended") {}
};

// The person's memories are there, but the service can't read them. It has
// changed nothing.
struct MemoryUnreadable : std::runtime_error {
  MemoryUnreadable() : runtime_error("the memories can't be read") {}
};

// Tasks share one, and call it from their own threads. A lookup is answered
// while another task's save is being judged.
class MemoryService {
public:
  // Know whether to request checked memories before sending the call, but
  // don't load a model until the service actually asks for a check.
  struct Judge {
    bool online;
    std::function<Provider &()> get;
    const OtariAttempt *otari = nullptr;
    // Which AI that is, for the lists of those that saw each memory: see
    // skink-memory's CONTRACT.md. Null if it isn't known.
    nlohmann::json ai = nullptr;
    Judge(Provider &provider)
        : online(provider.id != "native"), get([&provider]() -> Provider & { return provider; }) {}
    Judge(bool online, std::function<Provider &()> get)
        : online(online), get(std::move(get)) {}
  };

private:
  void tell(std::chrono::milliseconds wait, const std::atomic_bool &stop,
            const nlohmann::json &ai, const std::vector<std::string> &ids,
            const std::string &kind);
  using json = nlohmann::json;
  using Clock = std::chrono::steady_clock;
  struct Call {
    bool judges = false;    // the service asks an AI during this one
    bool abandoned = false; // nobody waits for it now
    bool judged = false;    // the AI has answered a question of its
    Clock::time_point giveUp;
    std::deque<json> questions;
    json reply;
  };
  std::mutex guard; // everything down to ended
  std::condition_variable changed;
  std::deque<std::string> outbox;
  std::map<int, std::shared_ptr<Call>> calls; // sent, and not replied to
  // The one call that the service's questions are about. It keeps this place
  // until its reply comes, even once abandoned: its questions must never go to
  // the AI of the next.
  std::shared_ptr<Call> judging;
  int serial = 0;
  bool ended = false;
  bool unreadable = false; // that's why it ended

  std::atomic_bool closing{false};
  std::unique_ptr<Cli> child; // used by the pipe's thread alone
  std::mutex joining;
  std::thread pipe;

  void run();
  void route(json message);
  void post(json message);
  void refuse(const json &question);
  void fail();
  json request(const std::string &method, json params,
               std::chrono::milliseconds timeout, const std::atomic_bool &stop,
               const Judge *judge = nullptr, bool inTurn = false);
  static json sample(Provider &judge, const json &params,
                     const std::atomic_bool &stop, bool inTurn,
                     const Judge &asked);

public:
  json tools;
  // stop ends the start, which can take a minute. Throws MemoryUnreadable.
  MemoryService(const std::atomic_bool &stop,
                const std::filesystem::path &runtime,
                const std::filesystem::path &storage);
  ~MemoryService();
  // judge decides what to keep, on the caller's thread. inTurn: the call is
  // part of a running chat turn. Otherwise the local model lets chats go first.
  // Throws CallStopped once stop is set, CallLate for a slow lookup and
  // CallUnsent. After anything else, look at hasEnded().
  json call(const Judge &judge, const std::atomic_bool &stop,
            const std::string &tool, json args, json meta = json::object(),
            bool inTurn = false);
  // Notes that an AI is about to be sent these memories, or with "chat" a chat
  // that used them. Returns once that's on the disk, or after a quarter of a
  // second: nothing is held back for it. Does nothing with an older service.
  void seen(const std::atomic_bool &stop, const json &ai,
            const std::vector<std::string> &ids, const std::string &kind = "seen");
  // The same, without waiting, for one that has answered already.
  void saw(const json &ai, const std::vector<std::string> &ids,
           const std::string &kind = "seen");
  // Another provider than that AI's answered: what's known of the one that did.
  // Null if it's the same, or not named.
  static json servedBy(const json &ai, const std::string &provider);
  // Whether the service keeps those lists, and so knows with_ids and skink/ai.
  bool notesAIs() const;
  // During these the service may ask the AI in use to judge.
  static bool asksModel(const std::string &tool, const json &args);
  // Whether a save made now would have to wait for another's judge.
  bool isJudging();
  bool hasEnded();
  // Only meaningful once hasEnded(): whether it ended because the store
  // couldn't be read, as opposed to any other failure.
  bool isUnreadable();
  // Fails every waiting call and stops the process.
  void close();
};
