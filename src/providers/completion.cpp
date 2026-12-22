#include "completion.h"
#include "chat_payload.h"
#include "local/inference.h"
#include "net/http.h"
#include "providers/provider.h"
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

} // namespace

namespace {

// Matches the shapes webPane.ts actually returns from pages__webpane_open
// (ui/src/acp/webPane.ts): a page the user never saw omits "title" entirely
// (page.shown===false, closed before it showed), and a page the site
// answered with an HTTP error carries "status" >= 400. Neither is a page
// worth naming as opened. A bot-check challenge has no field of its own to
// check here (skink-gecko exposes none today) and so isn't caught by this;
// that gap is accepted for now (SKK-400 review) since it only affects
// wording, not safety.
bool wasShownAndLive(const json &body) {
  auto title = body.find("title");
  if (title == body.end() || !title->is_string())
    return false;
  auto status = body.find("status");
  return status == body.end() || !status->is_number() ||
         status->get<double>() < 400;
}

// The url is the page's own, after any redirect it chose, so it isn't
// trusted input. Before this function existed it only ever reached the
// model inside tool-result JSON; naming it in the agent's own chat text is
// new, and that text is rendered as markdown, so any character that could
// open a link, image, emphasis or code span, or any control character,
// disqualifies it rather than being escaped (SKK-400 review).
bool unsafeForChatText(const string &url) {
  for (unsigned char c : url) {
    if (c < 0x20 || c == 0x7f)
      return true;
    switch (c) {
    case '[':
    case ']':
    case '(':
    case ')':
    case '`':
    case '<':
    case '>':
    case '*':
    case '_':
    case ' ':
      return true;
    }
  }
  return false;
}

} // namespace

std::string noToolSummaryReply(const common_chat_msg &lastTool) {
  static const string generic = "The tool returned without a summary.";
  if (lastTool.tool_name != "pages__webpane_open")
    return generic;
  // Never throws on an unexpected shape: a type_error here would fail the
  // whole turn, not just fall back to the line below.
  auto body = json::parse(lastTool.content, nullptr, false);
  if (!body.is_object() || !wasShownAndLive(body))
    return generic;
  auto it = body.find("url");
  if (it == body.end() || !it->is_string() || it->get<string>().empty())
    return generic;
  string url = it->get<string>();
  if (unsafeForChatText(url))
    return generic;
  return "Opened " + url + ".";
}

common_chat_msg chatCompletion(const Generation &step,
                               const atomic_bool &stopped, const string &url,
                               const string &model, const string &key,
                               Inference *local) {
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
  auto line = [&](string part) { stream.line(std::move(part)); };
  if (local)
    local->complete(request.dump(), stopped, line);
  else
    postJson(url, "Bearer " + key, request, &stopped, line);
  require(stream.done);
  if (stream.reason == "length")
    throw Truncated{};
  require(stream.reason ==
          (stream.msg.tool_calls.empty() ? "stop" : "tool_calls"));
  // A local model can stop immediately after a tool response. Never
  // retry an action just to generate a final message.
  if (stream.msg.content.empty() && stream.msg.tool_calls.empty()) {
    require(local && !step.messages.empty() &&
            step.messages.back().role == "tool");
    stream.msg.content = noToolSummaryReply(step.messages.back());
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
