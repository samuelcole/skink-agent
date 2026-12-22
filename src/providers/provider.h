#pragma once
#include "agent.h"
#include <atomic>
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
  // Loads whatever background work needs, or throws MemoryRefusal.
  virtual void prepare() {}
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
