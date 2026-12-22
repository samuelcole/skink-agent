#pragma once
#include "net/http.h"
#include "providers/provider.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

// The model and its queue live entirely inside the ACP process. Idle for too
// long with no generation, it frees the model and reloads (re-checking free
// memory) on the next one.
//
// Exactly one load runs at a time, tracked by `loading` under `guard`. A
// normal (re)load - start(), or a lazy reload inside prepare()/complete() -
// still runs synchronously, holding `guard` throughout, same as ever. Only
// startBackground() (the opt-in gecko startup path) loads on its own
// thread, without holding `guard` while it works: a concurrent prepare() or
// complete() finds `loading` true, releases `guard` and waits, polling the
// caller's stop flag roughly every 100ms, so a cancel still returns
// promptly instead of blocking for the whole load. A wait that ends because
// the load it waited for failed reports that failure directly, never
// starting a second load for it; a request that finds no load in flight
// (even after an earlier one failed) retries on its own, same as today.
class Inference {
  struct State;
  std::unique_ptr<State> state;
  std::string modelPath;
  // Estimated at each load attempt. Atomic because buildState() (unlike
  // the rest of this class) runs without `guard` held, so a concurrent
  // prepare()'s pressured-refusal path (which reads this without waiting
  // for a load) must never race a plain read/write with it.
  std::atomic<std::uint64_t> required{0};
  bool backgroundLoad = false; // Set only by startBackground(); see loadLocked.
  std::mutex guard;
  std::chrono::steady_clock::time_point lastUse;
  std::thread idler;
  std::mutex idleMutex;
  std::condition_variable idleWake;
  std::atomic_bool idleStop{false};

  bool loading = false;
  std::condition_variable loadWake;
  std::exception_ptr loadError;
  std::thread loader;          // Only used by startBackground().
  std::atomic_bool abandon{false};

  // Builds params from scratch and loads the model, throwing MemoryRefusal
  // rather than allocating into a machine with too little free memory, or
  // ModelMissing (only once backgroundLoad is set) when the file itself
  // isn't there. Touches no member but `modelPath`, `backgroundLoad`,
  // `required` and `abandon` - never `state`, `loading` or `loadError` -
  // so it is safe to call without `guard` held, and loadLocked's callers
  // (which do hold `guard` throughout) are unaffected either way.
  std::unique_ptr<State> buildState();
  void loadLocked(); // publish(buildState()); caller still holds `guard`.
  // Caller holds `guard`. Publishes a successfully built state: assigns
  // it, marks the idle clock fresh (a load finishing must not look idle
  // already), and - the first time this instance ever has a model loaded,
  // whichever path got there - starts the idler thread that watches it.
  void publish(std::unique_ptr<State> built);
  void idleLoop();
  // Caller holds `lock` (already locked on `guard`) on entry and on return.
  // If a load is in flight, waits for it, releasing `lock` while it does
  // and polling `stop` so a cancel returns promptly rather than waiting out
  // the whole load. Returns true if it had to wait for someone else's load
  // at all (whether that load went on to succeed or fail).
  bool waitForLoad(std::unique_lock<std::mutex> &lock,
                   const std::atomic_bool &stop);

public:
  Inference();
  ~Inference();
  void start(const std::string &model);
  // Begins the whole startup load (file check, memory estimate, load,
  // probe) on a dedicated thread and returns at once. onDone runs exactly
  // once, off the caller's thread, when that load ends either way; never
  // invoked at all if the destructor runs first (abandon).
  void startBackground(const std::string &model,
                       std::function<void(ModelLoadOutcome)> onDone);
  void prepare(const std::atomic_bool &stop);
  void complete(const std::string &body, const std::atomic_bool &stop,
                const LineHandler &line);
};
