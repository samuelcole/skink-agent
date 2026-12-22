#include "memory/service.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <chrono>
#include <set>
using namespace std;
using namespace std::chrono_literals;
using json = nlohmann::json;
namespace {
string utf8(const filesystem::path &path) {
  auto bytes = path.u8string();
  return {bytes.begin(), bytes.end()};
}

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
      "USERPROFILE=" + utf8(storage),
      "PATH=" + environmentVariable("SystemRoot") + "\\System32",
#else
      "PATH=/usr/bin:/bin",
#endif
      "HOME=" + utf8(storage), "HF_HUB_OFFLINE=1",
      "HF_HUB_DISABLE_IMPLICIT_TOKEN=1",
      "HF_HOME=" + utf8(runtime / "hf-cache"),
      // Otherwise skink-memory looks in the new store's empty models
      // directory.
      "SENTENCE_TRANSFORMERS_HOME=" + utf8(runtime / "hf-cache" / "hub")};
}

vector<string> command(Provider &provider, const filesystem::path &runtime,
                       const filesystem::path &storage) {
  require(provider.id == "native" && runtime.is_absolute() &&
          storage.is_absolute());
  filesystem::create_directories(storage);
  return {utf8((runtime / python).make_preferred()),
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
          utf8(storage),
          "--llm",
          "client",
          "--embedding",
          "st:all-MiniLM-L6-v2"};
}
} // namespace

MemoryService::MemoryService(Provider &provider, const atomic_bool &stop,
                             const filesystem::path &runtime,
                             const filesystem::path &storage)
    : model(provider), stopped(stop),
      child(command(provider, runtime, storage), utf8(storage),
            environment(runtime, storage)) {
  request("initialize",
          {{"protocolVersion", "2025-06-18"},
           {"capabilities", {{"sampling", json::object()}}},
           {"clientInfo", {{"name", "skink-agent"}, {"version", "0.2.0"}}}},
          90s);
  send({{"method", "notifications/initialized"}});
  tools = request("tools/list", json::object(), 10s);
  set<string> required{"retain", "recall", "delete", "consolidate"};
  for (const auto &tool : tools.at("tools"))
    required.erase(tool.at("name").get<string>());
  require(required.empty());
}

void MemoryService::send(json message) {
  message["jsonrpc"] = "2.0";
  child.send(message.dump() + "\n", stopped);
}

json MemoryService::sample(const json &params) {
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
  // A sample triggered from inside an already-running chat turn never waits
  // out memory pressure (the model is already resident); only sampling for
  // work that arrived on its own does, via Local::generate's "memory" check.
  auto reply =
      model.generate({inTurn ? "memory-turn" : "memory", messages, {}, {}});
  return {{"role", "assistant"},
          {"model", "native"},
          {"stopReason", "endTurn"},
          {"content", {{"type", "text"}, {"text", reply.content}}}};
}

json MemoryService::request(string method, json params,
                            chrono::milliseconds timeout) {
  const string tool = params.value("name", "");
  bool sampling = tool == "retain" || tool == "delete";
  auto deadline = chrono::steady_clock::now() + timeout;
  int id = ++serial;
  send({{"id", id}, {"method", method}, {"params", params}});
  for (;;) {
    require(!stopped && chrono::steady_clock::now() < deadline);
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
    try {
      require(sampling && message.at("method") == "sampling/createMessage");
      response["result"] = sample(message.at("params"));
    } catch (...) {
      response["error"] = {{"code", -32603},
                           {"message", "Sampling unavailable"}};
    }
    send(std::move(response));
  }
}

json MemoryService::call(const string &tool, json args, json meta) {
  auto result =
      request("tools/call",
              {{"name", tool},
               {"arguments", std::move(args)},
               {"_meta", std::move(meta)}},
              tool == "recall"
                  ? 2500ms
                  : (tool == "retain" || tool == "delete" ? 300000ms : 5000ms));
  require(!result.value("isError", false));
  return result.at("structuredContent");
}
