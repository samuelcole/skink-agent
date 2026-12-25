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
#include <optional>
#include <thread>

// The model and its queue live entirely inside the ACP process. Idle for too
// long with no generation, it frees the model and reloads (re-checking free
// memory) on the next one.
//
// `loading`, under `guard`, tracks the one load that can be in flight.
// start()/loadLocked() still load synchronously, holding `guard` the whole
// time. Only startBackground() loads on its own thread without holding
// `guard`, so a concurrent prepare()/complete() can see `loading`, release
// `guard` and poll the caller's stop flag instead of blocking on it.
class Inference {
  struct State;
  std::unique_ptr<State> state;
  std::string modelPath;
  std::uint64_t required = 0;
  bool backgroundLoad = false; // Set only by startBackground(); see loadLocked.
  std::mutex guard;
  std::atomic_int chats{0}; // Generations for a chat, waiting or running.
  std::chrono::steady_clock::time_point lastUse;
  std::thread idler;
  std::mutex idleMutex;
  std::condition_variable idleWake;
  std::atomic_bool idleStop{false};
  bool idleLoaded = false; // under idleMutex: a model was loaded since it looked

  bool loading = false;
  std::condition_variable loadWake;
  std::exception_ptr loadError;
  std::thread loader;          // Only used by startBackground().
  std::atomic_bool abandon{false};

  // Loads the model, throwing MemoryRefusal, or ModelMissing once
  // backgroundLoad is set, for a missing file. Safe without `guard` held:
  // touches only modelPath, backgroundLoad, required and abandon.
  std::unique_ptr<State> buildState();
  void loadLocked(); // publish(buildState()); caller still holds `guard`.
  // Caller holds `guard`. Starts the idler the first time any load
  // succeeds, whichever path got there.
  void publish(std::unique_ptr<State> built);
  void idleLoop();
  // Caller holds `lock` on entry and on return. Waits out a load in
  // flight, polling `stop` so a cancel returns promptly. True if it had
  // to wait at all.
  bool waitForLoad(std::unique_lock<std::mutex> &lock,
                   const std::atomic_bool &stop);
  // Takes `guard`, which another generation can hold for two minutes. Throws
  // once `stop` is set.
  std::unique_lock<std::mutex> turn(const std::atomic_bool &stop);

public:
  Inference();
  ~Inference();
  void start(const std::string &model);
  // Begins the whole startup load on its own thread and returns at once.
  // onDone runs exactly once when that load ends, unless the destructor
  // (abandon) runs first.
  void startBackground(const std::string &model,
                       std::function<void(ModelLoadOutcome)> onDone);
  void prepare(const std::atomic_bool &stop);
  // Thrown to background work when a chat needs the model. Run it again.
  struct Yielded {};
  void complete(const std::string &body, const std::atomic_bool &stop,
                const LineHandler &line, bool background = false);
};
