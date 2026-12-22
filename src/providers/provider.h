#pragma once
#include "agent.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <string>

// One synchronous step. Only the agent loop may execute returned tool calls.
struct Generation {
  const std::string &session;
  const std::vector<common_chat_msg> &messages;
  const std::vector<common_chat_tool> &tools;
  const agent_cpp::ResponseCallback &chunk;
};

struct Truncated {};

// The outcome of a startup background load (see Provider::startBackground),
// reported once to that call's onDone. Mirrors the two in-band failure
// reasons a later request can still hit (memory, model_missing); any other
// failure carries neither flag, for the generic "load_failed" startup
// reason, which no later request reports on its own (it falls back to the
// existing turn_failed there instead).
struct ModelLoadOutcome {
  bool ok = false;
  bool memory = false, missing = false;
  std::uint64_t required = 0, available = 0;
};

class Provider {
protected:
  const std::atomic_bool &stopped;
  Provider(std::string id, std::string name, std::string store,
           const std::atomic_bool &stop)
      : stopped(stop), id(std::move(id)), name(std::move(name)),
        store(std::move(store)) {}

public:
  const std::string id, name, store;
  virtual ~Provider() = default;
  // Called once after locking the store. Returns the model ID for this
  // connection.
  virtual std::string start() = 0;
  // Only the local provider, in gecko mode with SKINK_BACKGROUND_LOAD=1,
  // overrides this: begins the whole startup load (file check, memory
  // estimate, load, probe) on a dedicated thread and returns at once,
  // without loading anything on the caller's thread. onDone runs exactly
  // once, off the caller's thread, when that load ends either way. Every
  // other provider's start() already returns once ready, so this default
  // is never called for them.
  virtual void startBackground(std::function<void(ModelLoadOutcome)>) {}
  // Loads whatever background work needs, or throws MemoryRefusal or
  // ModelMissing. Waits for a startup load already in progress rather than
  // starting a second one, polling stop so a cancel returns promptly.
  virtual void prepare(const std::atomic_bool &stop) { (void)stop; }
  virtual common_chat_msg generate(const Generation &step) = 0;
};

std::unique_ptr<Provider> selectProvider(const std::string &source,
                                         const std::string &root,
                                         const std::atomic_bool &stop);

std::unique_ptr<Provider> localProvider(const std::string &source,
                                        const std::string &root,
                                        const std::atomic_bool &stop);
std::unique_ptr<Provider> configuredGateway(const std::string &root,
                                            const std::atomic_bool &stop,
                                            const nlohmann::json &config);
std::unique_ptr<Provider> gateway(const std::string &root,
                                  const std::atomic_bool &stop);
