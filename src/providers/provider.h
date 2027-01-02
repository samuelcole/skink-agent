#pragma once
#include "agent.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

struct OtariResponse;
// An attempt begins with nullptr; a completed reply reports the observed facts.
// Failures and interrupted replies do not complete the attempt.
using OtariAttempt = std::function<void(const OtariResponse *)>;

// One synchronous step. Only the agent loop may execute returned tool calls.
struct Generation {
  const std::string &session;
  const std::vector<common_chat_msg> &messages;
  const std::vector<common_chat_tool> &tools;
  const agent_cpp::ResponseCallback &chunk;
  // The tools are listed, because some servers refuse a chat that used tools
  // without them, but none may be called.
  bool speakOnly = false;
  // Ends this step instead of the provider's own flag, for work that outlives
  // the turn it came from.
  const std::atomic_bool *stop = nullptr;
  // The longest reply requested through Chat Completions, thinking included.
  // Some models spent all 1,024 tokens thinking. Give ordinary requests as
  // much room as the memory judge, which sets its own limit separately.
  static constexpr int kGatewayReplyTokens = 4096;
  int maxTokens = kGatewayReplyTokens;
  // Told true when the server has too much to do and the step waits to ask it
  // again, and false when it does. Without this, such a step fails at once.
  const std::function<void(bool)> *held = nullptr;
  const OtariAttempt *otari = nullptr;
};

// The provider rejected the input before producing any output. Distinct
// from a reply that ran out of tokens after generation began.
struct ContextTooLong {};
struct Truncated {};

// The outcome of a startup background load, reported once to onDone. memory
// and missing mirror the two in-band failure reasons a later request can
// hit too; neither flag set means the generic load_failed/turn_failed case.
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
  // Which sign-in it's used with, if the application says. Two at one server
  // share its id, but not what they were told.
  std::string account;
  std::string company; // Optional display label, never part of routing.
  std::string who() const { return account.empty() ? id : id + "/" + account; }
  // Set once the person has left that account. Everything that was made for it
  // shares this, and none of it asks anything again: see Session::leaveAccount().
  std::shared_ptr<std::atomic_bool> left =
      std::make_shared<std::atomic_bool>(false);
  // Whether the other is reached with the very same key, so that only its model
  // can differ. The window's service for ChatGPT has one for each message.
  virtual bool sameKey(const Provider &) const { return false; }
  virtual ~Provider() = default;
  // What the browser said about this AI with the message it was made for: see
  // Session::readAISnapshot(). Set before anything else has it. Null if nothing.
  nlohmann::json facts = nullptr;
  // The name of the model on this computer. Online, the browser says which.
  virtual std::string localModel() const { return "unknown"; }
  // Called once after locking the store. Returns the model ID for this
  // connection.
  virtual std::string start() = 0;
  // Only the local provider overrides this: begins the whole startup load
  // on its own thread and returns at once; onDone runs once, when that
  // load ends either way.
  virtual void startBackground(std::function<void(ModelLoadOutcome)>) {}
  // Loads whatever background work needs, or throws MemoryRefusal or
  // ModelMissing; waits for a load in progress, polling stop, rather than
  // starting a second one.
  virtual void prepare(const std::atomic_bool &stop) { (void)stop; }
  virtual common_chat_msg generate(const Generation &step) = 0;
};

std::unique_ptr<Provider> selectProvider(const std::string &source,
                                         const std::string &root,
                                         const std::atomic_bool &stop);

std::unique_ptr<Provider> localProvider(const std::string &source,
                                        const std::string &root,
                                        const std::atomic_bool &stop);
// Where requests for a configured server go. The same address, except for one
// that has moved.
std::string gatewayRequestApi(const std::string &api);
std::unique_ptr<Provider> configuredGateway(const std::string &root,
                                            const std::atomic_bool &stop,
                                            const nlohmann::json &config);
std::unique_ptr<Provider> gateway(const std::string &root,
                                  const std::atomic_bool &stop);
