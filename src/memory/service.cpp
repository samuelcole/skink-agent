#include "net/http.h"
#include "memory/service.h"
#include "agent/check.h"
#include "platform/platform.h"
#include "platform/text.h"
#include <algorithm>
#include <chrono>
#include <set>
using namespace std;
using namespace std::chrono_literals;
using json = nlohmann::json;
namespace {
#ifdef _WIN32
constexpr auto python = "python/python.exe";
#else
constexpr auto python = "python/bin/python3.12";
#endif

// Everything the service gets; nothing of the agent's own environment.
vector<string> environment(const filesystem::path &runtime,
                           const filesystem::path &storage) {
  return {
#ifdef _WIN32
      // Python finds the home folder by USERPROFILE. libuv adds SystemRoot.
      "USERPROFILE=" + utf8Path(storage),
      "PATH=" + environmentVariable("SystemRoot") + "\\System32",
#else
      "PATH=/usr/bin:/bin",
#endif
      "HOME=" + utf8Path(storage), "HF_HUB_OFFLINE=1",
      "HF_HUB_DISABLE_IMPLICIT_TOKEN=1",
      "HF_HOME=" + utf8Path(runtime / "hf-cache"),
      // Otherwise skink-memory looks in the new store's empty models
      // directory.
      "SENTENCE_TRANSFORMERS_HOME=" + utf8Path(runtime / "hf-cache" / "hub")};
}

vector<string> command(const filesystem::path &runtime,
                       const filesystem::path &storage) {
  require(runtime.is_absolute() && storage.is_absolute());
  filesystem::create_directories(storage);
  return {utf8Path((runtime / python).make_preferred()),
          "-I",
          "-B",
          // Windows would otherwise read and write its own code page.
          "-X",
          "utf8",
          "-c",
          "from skink_memory.cli import main; main()",
          "--backend",
          "milamem",
          "--storage",
          utf8Path(storage),
          "--llm",
          "client",
          "--embedding",
          "st:all-MiniLM-L6-v2"};
}
} // namespace

MemoryService::MemoryService(const atomic_bool &stop,
                             const filesystem::path &runtime,
                             const filesystem::path &storage)
    : child(make_unique<Cli>(command(runtime, storage), utf8Path(storage),
                             environment(runtime, storage))) {
  pipe = thread([this] { run(); });
  try {
    request("initialize",
            {{"protocolVersion", "2025-06-18"},
             {"capabilities", {{"sampling", json::object()}}},
             {"clientInfo", {{"name", "skink-agent"}, {"version", "0.2.0"}}}},
            // A slow Mac's first start took 64 seconds. Nothing waits for this.
            180s, stop);
    {
      lock_guard lock(guard);
      post({{"method", "notifications/initialized"}});
    }
    tools = request("tools/list", json::object(), 10s, stop);
    set<string> required{"retain", "recall", "delete", "consolidate"};
    for (const auto &tool : tools.at("tools"))
      required.erase(tool.at("name").get<string>());
    require(required.empty());
  } catch (...) {
    close();
    if (unreadable) // the pipe's thread is gone
      throw MemoryUnreadable();
    throw;
  }
}

MemoryService::~MemoryService() { close(); }

void MemoryService::close() {
  closing = true;
  fail();
  lock_guard lock(joining);
  if (pipe.joinable())
    pipe.join();
  child.reset();
}

void MemoryService::fail() {
  lock_guard lock(guard);
  ended = true;
  changed.notify_all();
}

bool MemoryService::hasEnded() {
  lock_guard lock(guard);
  return ended;
}

bool MemoryService::isUnreadable() {
  lock_guard lock(guard);
  return unreadable;
}

bool MemoryService::isJudging() {
  lock_guard lock(guard);
  return judging != nullptr;
}

// Call with guard.
void MemoryService::post(json message) {
  message["jsonrpc"] = "2.0";
  outbox.push_back(message.dump() + "\n");
  changed.notify_all();
}

// Call with guard.
void MemoryService::refuse(const json &question) {
  post({{"id", question.at("id")},
        {"error", {{"code", -32603}, {"message", "Sampling unavailable"}}}});
}

// The pipe's thread. It sleeps while nothing is asked.
void MemoryService::run() {
  try {
    string buffer;
    for (;;) {
      deque<string> out;
      {
        unique_lock lock(guard);
        changed.wait(lock, [this] {
          return ended || !outbox.empty() || !calls.empty();
        });
        if (ended)
          return;
        out.swap(outbox);
        // Without this, a service that hangs would only make lookups late.
        const auto now = Clock::now();
        for (const auto &[id, call] : calls)
          require(!call->abandoned || now < call->giveUp);
      }
      for (auto &message : out)
        child->send(std::move(message), closing);
      child->poll(buffer);
      for (size_t end; (end = buffer.find('\n')) != string::npos;) {
        auto message = json::parse(buffer.substr(0, end));
        buffer.erase(0, end + 1);
        require(message.at("jsonrpc") == "2.0");
        if (message.contains("id"))
          route(std::move(message));
      }
    }
  } catch (...) {
    // skink-memory's CONTRACT.md: a store that's there and can't be read.
    const bool cannotRead = !closing && child->exitCode() == 3;
    {
      lock_guard lock(guard);
      unreadable = unreadable || cannotRead;
    }
    fail();
  }
}

void MemoryService::route(json message) {
  lock_guard lock(guard);
  if (message.contains("method")) {
    if (judging && !judging->abandoned &&
        message.at("method") == "sampling/createMessage")
      judging->questions.push_back(std::move(message));
    else
      refuse(message);
  } else {
    const auto found = calls.find(message.at("id").get<int>());
    if (found == calls.end())
      return;
    // A read can fail after startup. Retire the connection rather than
    // reporting its cached tools as proof that the store still works.
    if (message.value(json::json_pointer("/result/isError"), json()) == true &&
        message.value(json::json_pointer("/result/structuredContent/reason"),
                      json()) == "unreadable") {
      unreadable = ended = true;
    }
    found->second->reply = std::move(message);
    if (judging == found->second)
      judging.reset();
    calls.erase(found);
  }
  changed.notify_all();
}

json MemoryService::sample(Provider &judge, const json &params,
                           const atomic_bool &stop, bool inTurn,
                           const Judge &asked) {
  vector<common_chat_msg> messages;
  auto append = [&](string role, string text) {
    common_chat_msg item;
    item.role = std::move(role);
    item.content = std::move(text);
    messages.push_back(std::move(item));
  };
  if (params.contains("systemPrompt"))
    append("system", params.at("systemPrompt"));
  for (auto &item : params.at("messages")) {
    string role = item.at("role");
    require((role == "assistant" || role == "user") &&
            item.at("content").at("type") == "text");
    append(role, item.at("content").at("text"));
  }
  require(!messages.empty());
  // An online model may think for well over 1,000 tokens before it answers,
  // and one that runs out has judged nothing: the message isn't saved.
  Generation step{inTurn ? "memory-turn" : "memory-behind",
                  messages, {}, {}, false, &stop, 4096};
  // Otari can pass a question on to another provider than was expected.
  string served;
  const OtariAttempt track = [&](const OtariResponse *facts) {
    if (facts)
      served = facts->provider;
    if (asked.otari)
      (*asked.otari)(facts);
  };
  if (asked.otari || asked.ai.is_object())
    step.otari = &track;
  auto reply = judge.generate(step);
  json answer = {{"role", "assistant"},
                 {"model", judge.id},
                 {"stopReason", "endTurn"},
                 {"content", {{"type", "text"}, {"text", reply.content}}}};
  if (auto other = servedBy(asked.ai, served); other.is_object())
    answer["_meta"]["skink/ai"] = std::move(other);
  return answer;
}

bool MemoryService::notesAIs() const {
  const auto &offered = tools.at("tools");
  return any_of(offered.begin(), offered.end(),
                [](const auto &tool) { return tool.at("name") == "memory_seen"; });
}

json MemoryService::servedBy(const json &ai, const string &provider) {
  if (!ai.is_object() || provider.empty() || provider == ai.value("servingProvider", ""))
    return nullptr;
  auto other = ai;
  other["servingProvider"] = provider;
  other["zeroRetention"] = "unknown";
  return other;
}

void MemoryService::seen(const atomic_bool &stop, const json &ai,
                         const vector<string> &ids, const string &kind) {
  tell(250ms, stop, ai, ids, kind);
}

void MemoryService::saw(const json &ai, const vector<string> &ids,
                        const string &kind) {
  static const atomic_bool never{false};
  tell(0ms, never, ai, ids, kind);
}

void MemoryService::tell(chrono::milliseconds wait, const atomic_bool &stop,
                         const json &ai, const vector<string> &ids,
                         const string &kind) {
  constexpr ptrdiff_t most = 1000; // in one call
  auto known = ids;
  erase(known, "");
  if (known.empty() || !notesAIs())
    return;
  const auto until = Clock::now() + wait; // for all of them together
  for (auto at = known.begin(); at != known.end();) {
    const auto end = at + min(most, known.end() - at);
    json params = {{"name", "memory_seen"},
                   {"arguments", {{"ids", vector<string>(at, end)}, {"kind", kind}}},
                   {"_meta", json::object()}};
    if (ai.is_object())
      params["_meta"]["skink/ai"] = ai;
    at = end;
    try {
      // Sent even with no time left to wait for the answer.
      request("tools/call", std::move(params),
              max(0ms, chrono::duration_cast<chrono::milliseconds>(until - Clock::now())), stop);
    } catch (const CallStopped &) {
      throw;
    } catch (...) {
      // The message goes all the same.
    }
  }
}

bool MemoryService::asksModel(const string &tool, const json &args) {
  if (tool == "memory_forget" && args.contains("reason")) {
    const auto reason = codePoints(args.at("reason").get_ref<const string &>());
    return !ranges::all_of(reason, isSpace);
  }
  return tool == "retain" || tool == "delete" || tool == "memory_edit";
}

json MemoryService::request(const string &method, json params,
                            chrono::milliseconds timeout,
                            const atomic_bool &stop, const Judge *judge,
                            bool inTurn) {
  const string tool = params.value("name", "");
  const auto call = make_shared<Call>();
  call->judges = judge != nullptr;
  unique_lock lock(guard);
  // In short steps, because nothing announces that stop was set.
  while (call->judges && judging && !ended) {
    if (stop)
      throw CallStopped();
    changed.wait_for(lock, 20ms);
  }
  if (ended)
    throw CallUnsent();
  if (stop)
    throw CallStopped();
  if (call->judges)
    judging = call;
  const int id = ++serial;
  calls[id] = call;
  post({{"id", id}, {"method", method}, {"params", std::move(params)}});
  auto deadline = Clock::now() + timeout;
  const auto abandon = [&] {
    call->abandoned = true;
    // Nothing depends on this one. Without an answer the service still works.
    if (tool == "memory_seen") {
      calls.erase(id);
      return;
    }
    // A lookup takes well under a second, a save as long as its judge.
    call->giveUp = Clock::now() + (tool == "recall" ? 30s : 300s);
    for (const auto &question : call->questions)
      refuse(question);
    call->questions.clear();
  };
  for (;;) {
    if (!call->reply.is_null())
      return call->reply.at("result");
    require(!ended);
    if (stop) {
      // Without its AI, the service would delete by crude rules and still
      // report success.
      if (tool == "delete") {
        ended = true;
        changed.notify_all();
        throw runtime_error("stopped during a delete");
      }
      abandon();
      throw CallStopped(call->judged);
    }
    if (Clock::now() >= deadline) {
      if (tool == "recall" || tool == "memory_seen") {
        abandon();
        throw CallLate();
      }
      ended = true;
      changed.notify_all();
      throw runtime_error("the memory service doesn't answer");
    }
    if (call->questions.empty()) {
      changed.wait_for(lock, 20ms);
      continue;
    }
    const json question = std::move(call->questions.front());
    call->questions.pop_front();
    lock.unlock();
    const auto asked = Clock::now();
    json answer;
    try {
      answer = sample(judge->get(), question.at("params"), stop, inTurn, *judge);
    } catch (...) {
    }
    lock.lock();
    // The model has limits of its own, and may have let a long chat go first.
    deadline += Clock::now() - asked;
    // Stopped meanwhile: the answer may be cut short, and the save starts over.
    if (answer.is_null() || (stop && tool == "retain")) {
      refuse(question);
    } else {
      call->judged = true;
      post({{"id", question.at("id")}, {"result", std::move(answer)}});
    }
  }
}

json MemoryService::call(const Judge &judge, const atomic_bool &stop,
                         const string &tool, json args, json meta,
                         bool inTurn) {
  // A plain forget needs neither a model nor the newer service arguments.
  const bool asks = asksModel(tool, args);
  if (tool == "memory_forget" && !asks)
    args.erase("reason");
  // Memories from before passwords were looked for can hold one. The service
  // keeps those from an online model, to answer with or to judge with.
  if (judge.online && (tool == "recall" || asks))
    args["checked_only"] = true;
  if (asks && judge.ai.is_object() && notesAIs())
    meta["skink/ai"] = judge.ai;
  auto result =
      request("tools/call",
              {{"name", tool},
               {"arguments", std::move(args)},
               {"_meta", std::move(meta)}},
              tool == "recall" ? 2500ms : (asks ? 300000ms : 5000ms),
              stop, asks ? &judge : nullptr, inTurn);
  require(!result.value("isError", false));
  return result.at("structuredContent");
}
