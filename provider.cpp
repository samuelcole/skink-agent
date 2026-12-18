#include "provider.h"
#include "chat_payload.h"
#include "codex.h"
#include "http.h"
#include "inference.h"
#include <hash/hash.h>
#include <iostream>
#include <regex>
#include <stdexcept>
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;

ChatPayload::ChatPayload(const Generation &step) {
  for (const auto &m : step.messages) {
    json item = {{"role", m.role}, {"content", m.content}};
    if (!m.tool_call_id.empty())
      item["tool_call_id"] = m.tool_call_id;
    for (auto &t : m.tool_calls)
      item["tool_calls"].push_back(
          {{"id", t.id},
           {"type", "function"},
           {"function", {{"name", t.name}, {"arguments", t.arguments}}}});
    messages.push_back(std::move(item));
  }
  for (const auto &t : step.tools)
    tools.push_back({{"type", "function"},
                     {"function",
                      {{"name", t.name},
                       {"parameters", json::parse(t.parameters)},
                       {"description", t.description}}}});
}

namespace {
void require(bool ok) {
  if (!ok)
    throw runtime_error("Invalid or interrupted response");
}
struct Stream {
  ResponseCallback on_chunk;
  string_view key;
  string pending;
  string reason;
  bool done = false;
  common_chat_msg msg;
  void line(string s) {
    if (!s.empty() && s.back() == '\r')
      s.pop_back();
    if (!s.starts_with("data:"))
      return;
    s.erase(0, 5);
    if (s.starts_with(" "))
      s.erase(0, 1);
    if (s == "[DONE]") {
      done = true;
      return;
    }
    auto frame = json::parse(s);
    require(!frame.contains("error"));
    if (!frame.contains("choices") && frame.contains("usage"))
      return;
    auto choices = frame.at("choices");
    if (choices.empty())
      return;
    auto finish = choices.at(0)["finish_reason"];
    if (finish.is_string())
      reason = finish.get<string>();
    auto d = choices.at(0).at("delta");
    if (d["content"].is_string()) {
      auto text = d["content"].get<string>();
      if (!text.empty()) {
        msg.content += text;
        // Hold only a possible credential prefix between SSE frames.
        pending += text;
        size_t safe = pending.size();
        if (!key.empty()) {
          require(pending.find(key) == string::npos);
          safe = pending.find(key.front());
          while (safe != string::npos &&
                 !key.starts_with(string_view(pending).substr(safe)))
            safe = pending.find(key.front(), safe + 1);
          if (safe == string::npos)
            safe = pending.size();
        }
        if (on_chunk && safe)
          on_chunk(pending.substr(0, safe));
        pending.erase(0, safe);
      }
    }
    for (auto &c : d["tool_calls"]) {
      size_t i = c.at("index");
      require(i <= msg.tool_calls.size() && i < 12);
      if (i == msg.tool_calls.size())
        msg.tool_calls.emplace_back();
      auto &call = msg.tool_calls[i];
      if (c["id"].is_string())
        call.id = c["id"];
      auto f = c.at("function");
      if (f["name"].is_string())
        call.name += f["name"].get<string>();
      if (f["arguments"].is_string())
        call.arguments += f["arguments"].get<string>();
    }
  }
};

common_chat_msg chatCompletion(const Generation &step,
                               const atomic_bool &stopped, const string &url,
                               const string &model, const string &key,
                               const string &socket) {
  ChatPayload payload(step);
  Stream stream;
  stream.on_chunk = step.chunk;
  stream.key = key;
  stream.msg.role = "assistant";
  json request = {{"model", model},
                  {"messages", std::move(payload.messages)},
                  {"temperature", 0},
                  {"stream", true},
                  {"max_tokens", 1024}};
  if (!payload.tools.empty())
    request["tools"] = std::move(payload.tools);
  postJson(url, key.empty() ? "" : "Bearer " + key, request, &stopped, socket,
           [&](string line) { stream.line(std::move(line)); });
  require(stream.done);
  if (stream.reason == "length")
    throw Truncated{};
  require(stream.reason ==
          (stream.msg.tool_calls.empty() ? "stop" : "tool_calls"));
  // A local model can stop immediately after a tool response. Never
  // retry an action just to generate a final message.
  if (stream.msg.content.empty() && stream.msg.tool_calls.empty()) {
    require(!socket.empty() && !step.messages.empty() &&
            step.messages.back().role == "tool");
    stream.msg.content = "See the tool result above.";
    if (step.chunk)
      step.chunk(stream.msg.content);
  }
  if (!key.empty()) {
    for (const auto &call : stream.msg.tool_calls)
      require(call.id.find(key) == string::npos &&
              call.name.find(key) == string::npos &&
              call.arguments.find(key) == string::npos);
    if (step.chunk && !stream.pending.empty())
      step.chunk(stream.pending);
  }
  return stream.msg;
}

class Local final : public Provider {
  Inference worker;
  const string binary, file;

public:
  Local(const string &binary, const string &file, const string &root,
        const atomic_bool &stop)
      : Provider("native", "Local GGUF", root, stop), binary(binary),
        file(file) {}
  string start() override {
    worker.start(binary.c_str(), file.c_str());
    return "local";
  }
  common_chat_msg generate(const Generation &step) override {
    require(!worker.socket.empty());
    return chatCompletion(step, stopped, "http://localhost/v1/chat/completions",
                          "local", "", worker.socket);
  }
};

class Gateway final : public Provider {
  const string api, model, key;

public:
  Gateway(const string &root, const atomic_bool &stop, const string &endpoint,
          const string &model, const string &key, const string &identity)
      : Provider("gateway-" + identity, "Gateway",
                 root + "/gateways/" + identity, stop),
        api(endpoint), model(model), key(key) {}
  string start() override { return model; }
  common_chat_msg generate(const Generation &step) override {
    return chatCompletion(step, stopped, api + "/chat/completions", model, key,
                          "");
  }
};

// Only the launching application writes this line, before readiness and ACP.
// Never accept a destination or a credential from a chat or a page tool.
unique_ptr<Provider> gateway(const string &root, const atomic_bool &stop) {
  string line;
  require(bool(getline(cin, line)) && line.size() <= 16384);
  const auto config = json::parse(line);
  const string api = config.at("api"), model = config.at("model"),
               key = config.at("key");
  static const regex endpoint(
      R"(^(https://[A-Za-z0-9.-]+|https?://(127\.0\.0\.1|localhost|\[::1\]))(:[0-9]{1,5})?(/[a-zA-Z0-9_-]+)*$)");
  require(api.size() <= 512 && regex_match(api, endpoint));
  require(!model.empty() && model.size() <= 256 &&
          model.find(key) == string::npos &&
          all_of(model.begin(), model.end(),
                 [](unsigned char c) { return c >= 33 && c <= 126; }));
  require(!key.empty() && all_of(key.begin(), key.end(), [](unsigned char c) {
    return c >= 33 && c <= 126;
  }));
  return make_unique<Gateway>(root, stop, api, model, key,
                              hash_sha256_hex(api.data(), api.size()));
}
} // namespace

unique_ptr<Provider> selectProvider(const string &binary, const string &source,
                                    const string &root,
                                    const atomic_bool &stop) {
  if (source == "--setup")
    return nullptr;
  if (root.empty())
    throw invalid_argument("Missing store");
  if (source == "--gateway")
    return gateway(root, stop);
  if (source == "--codex")
    return make_unique<Codex>(stop, root);
  if (source.starts_with("--"))
    throw invalid_argument("Unknown provider");
  return make_unique<Local>(binary, source, root, stop);
}
