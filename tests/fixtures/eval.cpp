// Only linked into eval-agent. Never run this executable on a real chat.
#include "providers/completion.h"
#include "providers/provider.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

namespace {
using nlohmann::json;

json message(const common_chat_msg &msg) {
  auto calls = json::array();
  for (const auto &call : msg.tool_calls)
    calls.push_back({{"id", call.id}, {"name", call.name},
                     {"arguments", call.arguments}});
  return {{"role", msg.role}, {"content", msg.content}, {"tool_calls", calls},
          {"tool_call_id", msg.tool_call_id}, {"tool_name", msg.tool_name}};
}

class ObservedLocal final : public Provider {
  std::unique_ptr<Provider> local;
  std::mutex guard;
  std::ofstream trace;
  size_t sequence = 0;

  void record(const json &event) { trace << event.dump() << std::endl; }
  void recordError(size_t id, const char *kind) {
    std::lock_guard lock(guard);
    record({{"reply_to", id}, {"error", kind}});
  }

public:
  ObservedLocal(std::unique_ptr<Provider> local, const char *path,
                const std::atomic_bool &stop)
      : Provider(local->id, local->name, local->store, stop),
        local(std::move(local)), trace(path) {
    trace.exceptions(std::ios::failbit | std::ios::badbit);
  }

  std::string start() override { return local->start(); }
  void startBackground(std::function<void(ModelLoadOutcome)> done) override {
    local->startBackground(std::move(done));
  }
  void prepare(const std::atomic_bool &stop) override { local->prepare(stop); }

  common_chat_msg generate(const Generation &step) override {
    auto messages = json::array(), tools = json::array();
    for (const auto &msg : step.messages)
      messages.push_back(message(msg));
    for (const auto &tool : step.tools)
      tools.push_back({{"name", tool.name}, {"description", tool.description},
                       {"parameters", tool.parameters}});
    size_t id;
    {
      std::lock_guard lock(guard);
      id = ++sequence;
      record({{"ask", id}, {"session", step.session}, {"messages", messages},
              {"tools", tools}, {"speak_only", step.speakOnly},
              {"requested_max_tokens", step.maxTokens}});
    }
    // Keep the arguments, chunk callback and exception behavior unchanged.
    common_chat_msg reply;
    try {
      reply = local->generate(step);
    } catch (const Truncated &) {
      recordError(id, "truncated");
      throw;
    } catch (const ContextTooLong &) {
      recordError(id, "context_too_long");
      throw;
    } catch (...) {
      recordError(id, "provider_error");
      throw;
    }
    const bool matchesFallback =
        !step.messages.empty() && step.messages.back().role == "tool" &&
        reply.tool_calls.empty() &&
        reply.content == noToolSummaryReply(step.messages.back());
    std::lock_guard lock(guard);
    record({{"reply_to", id}, {"response", message(reply)},
            {"matches_skink_fallback", matchesFallback}});
    return reply;
  }
};
} // namespace

std::unique_ptr<Provider> selectProvider(const std::string &source,
                                         const std::string &root,
                                         const std::atomic_bool &stop) {
  const char *path = std::getenv("SKINK_EVAL_TRACE");
  if (!path || !*path || !std::filesystem::is_regular_file(source))
    throw std::runtime_error("eval-agent requires a local model and trace path");
  return std::make_unique<ObservedLocal>(localProvider(source, root, stop), path,
                                         stop);
}
