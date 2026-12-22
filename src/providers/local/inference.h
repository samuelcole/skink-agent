#pragma once
#include "net/http.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

// The model and its queue live entirely inside the ACP process. Idle for too
// long with no generation, it frees the model and reloads (re-checking free
// memory) on the next one.
class Inference {
  struct State;
  std::unique_ptr<State> state;
  std::string modelPath;
  std::uint64_t required = 0; // Estimated at each load.
  std::mutex guard;
  std::chrono::steady_clock::time_point lastUse;
  std::thread idler;
  std::mutex idleMutex;
  std::condition_variable idleWake;
  std::atomic_bool idleStop{false};
  void loadLocked();
  void idleLoop();

public:
  Inference();
  ~Inference();
  void start(const std::string &model);
  void prepare();
  void complete(const std::string &body, const std::atomic_bool &stop,
                const LineHandler &line);
};
