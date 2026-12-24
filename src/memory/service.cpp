#include "memory/service.h"
#include "agent/check.h"
#include "platform/platform.h"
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
    : stopped(&stop),
      child(command(runtime, storage), utf8Path(storage),
            environment(runtime, storage)) {
  request("initialize",
          {{"protocolVersion", "2025-06-18"},
           {"capabilities", {{"sampling", json::object()}}},
           {"clientInfo", {{"name", "skink-agent"}, {"version", "0.2.0"}}}},
          // A slow Mac's first start took 64 seconds. Nothing waits for this.
          180s);
  send({{"method", "notifications/initialized"}});
  tools = request("tools/list", json::object(), 10s);
  set<string> required{"retain", "recall", "delete", "consolidate"};
  for (const auto &tool : tools.at("tools"))
    required.erase(tool.at("name").get<string>());
  require(required.empty());
}

void MemoryService::send(json message) {
  message["jsonrpc"] = "2.0";
  child.send(message.dump() + "\n", *stopped);
}

json MemoryService::sample(Provider &judge, const json &params) {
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
  auto reply = judge.generate({session, messages, {}, {}, false, stopped});
  return {{"role", "assistant"},
          {"model", judge.id},
          {"stopReason", "endTurn"},
          {"content", {{"type", "text"}, {"text", reply.content}}}};
}

json MemoryService::request(string method, json params,
                            chrono::milliseconds timeout, Provider *judge) {
  const string tool = params.value("name", "");
  bool sampling = tool == "retain" || tool == "delete";
  auto deadline = chrono::steady_clock::now() + timeout;
  int id = ++serial;
  send({{"id", id}, {"method", method}, {"params", params}});
  for (;;) {
    require(!*stopped && chrono::steady_clock::now() < deadline);
    auto end = buffer.find('\n');
    if (end == string::npos) {
      child.poll(buffer);
      continue;
    }
    auto message = json::parse(buffer.substr(0, end));
    buffer.erase(0, end + 1);
    require(message.at("jsonrpc") == "2.0");
    if (!message.contains("id"))
      continue;
    if (!message.contains("method")) {
      require(message.at("id") == id);
      return message.at("result");
    }
    json response = {{"id", message.at("id")}};
    const auto asked = chrono::steady_clock::now();
    try {
      require(sampling && judge && message.at("method") == "sampling/createMessage");
      response["result"] = sample(*judge, message.at("params"));
    } catch (...) {
      response["error"] = {{"code", -32603},
                           {"message", "Sampling unavailable"}};
    }
    // The model has limits of its own, and may have let a long chat go first.
    deadline += chrono::steady_clock::now() - asked;
    send(std::move(response));
  }
}

json MemoryService::call(Provider &judge, const atomic_bool &stop,
                         const string &tool, json args, json meta) {
  stopped = &stop;
  // Memories from before passwords were looked for can hold one. The service
  // keeps those from an online model, to answer with or to judge with.
  if (judge.id != "native" &&
      (tool == "recall" || tool == "retain" || tool == "delete"))
    args["checked_only"] = true;
  auto result =
      request("tools/call",
              {{"name", tool},
               {"arguments", std::move(args)},
               {"_meta", std::move(meta)}},
              tool == "recall"
                  ? 2500ms
                  : (tool == "retain" || tool == "delete" ? 300000ms : 5000ms),
              &judge);
  require(!result.value("isError", false));
  return result.at("structuredContent");
}
