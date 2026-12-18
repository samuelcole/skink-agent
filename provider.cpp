#include "provider.h"
#include "chat_payload.h"
#include "codex.h"
#include "http.h"
#include "inference.h"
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
  string reason;
  bool done = false;
  common_chat_msg msg;
  void line(string s) {
    if (!s.starts_with("data: "))
      return;
    s.erase(0, 6);
    if (s == "[DONE]") {
      done = true;
      return;
    }
    auto choices = json::parse(s).at("choices");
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
        if (on_chunk)
          on_chunk(text);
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
    ChatPayload payload(step);
    Stream stream;
    stream.on_chunk = step.chunk;
    stream.msg.role = "assistant";
    json request = {{"model", "local"},
                    {"messages", std::move(payload.messages)},
                    {"tools", std::move(payload.tools)},
                    {"temperature", 0},
                    {"stream", true},
                    {"max_tokens", 1024}};
    postJson("http://localhost/v1/chat/completions", "", request, &stopped,
             worker.socket, [&](string line) { stream.line(std::move(line)); });
    require(stream.done);
    if (stream.reason == "length")
      throw Truncated{};
    require(stream.reason ==
            (stream.msg.tool_calls.empty() ? "stop" : "tool_calls"));
    require((!stream.msg.content.empty() || !stream.msg.tool_calls.empty()));
    return stream.msg;
  }
};
} // namespace

unique_ptr<Provider> selectProvider(const string &binary, const string &source,
                                    const string &root,
                                    const atomic_bool &stop) {
  if (source == "--setup")
    return nullptr;
  if (root.empty())
    throw invalid_argument("Missing store");
  if (source == "--codex")
    return make_unique<Codex>(stop, root);
  if (source.starts_with("--"))
    throw invalid_argument("Unknown provider");
  return make_unique<Local>(binary, source, root, stop);
}
