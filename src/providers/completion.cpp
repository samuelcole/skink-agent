#include "completion.h"
#include "chat_payload.h"
#include "local/inference.h"
#include "net/http.h"
#include "providers/provider.h"
#include <regex>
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
// Require the documented Otari header (checked by postJson) and body
// code, never the human-readable detail. In SSE only error.code is required.
static bool matchesError(const string &body, const char *expected, bool sse = false) {
  if (body.empty() || body.find('\0') != string::npos)
    return false;
  // Don't let a second code or error silently overwrite the first.
  int codes = 0, errors = 0, nestedCodes = 0, statuses = 0;
  auto keys = [&](int depth, json::parse_event_t event, json &key) {
    if (event == json::parse_event_t::key) {
      if (depth == 1 && key == "code") ++codes;
      if (depth == 1 && key == "error") ++errors;
      if (depth == 1 && key == "status") ++statuses;
      if (depth == 2 && key == "code") ++nestedCodes;
    }
    return true;
  };
  auto reply = json::parse(body, keys, false);
  if (codes > 1 || errors > 1 || nestedCodes > 1 || !reply.is_object() ||
      (codes && reply["code"] != expected) || (!sse && !codes))
    return false;
  if (sse && statuses && (statuses != 1 || !reply["status"].is_number_integer() ||
                          reply["status"] != 400))
    return false;
  if (sse && reply["error"] == "ChatGPT unavailable")
    return codes == 1 && statuses == 1;
  const auto error = reply.find("error");
  if (error == reply.end())
    return !sse;
  return error->is_object() && (error->contains("code")
                                   ? error->at("code") == expected : !sse);
}

// Only replay a request the gateway says no candidate ran. A mention of
// temperature in some other validation error isn't enough.
bool rejectsTemperature(const string &body) {
  // The JSON reader treats a raw NUL as EOF, hiding any trailing bytes.
  if (body.find('\0') != string::npos)
    return false;
  auto reply = json::parse(body, nullptr, false);
  if (!reply.contains("error"))
    return false;
  const auto &error = reply.at("error");
  if (!error.contains("code") || error.at("code") != "all_candidates_rejected" ||
      !error.contains("message") || !error.at("message").is_string())
    return false;
  static const regex refusal(
      R"((No model accepted the request \([1-9][0-9]{0,3} attempts?\): )?)"
      R"(This model doesn't support the temperature field\. Remove temperature and try again\.)");
  return regex_match(error.at("message").get_ref<const string &>(), refusal);
}

struct Stream {
  ResponseCallback on_chunk;
  string_view key;
  string pending;
  string reason;
  bool done = false;
  long refusal = 0, retryAfter = 0;
  bool tooLong = false;
  common_chat_msg msg;
  void line(string s) {
    if (refusal && !tooLong)
      return;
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
    // Only a terminal input refusal can be retried. Even a later data
    // frame contradicts it; keepalives and [DONE] above are harmless.
    require(!tooLong);
    auto frame = json::parse(s);
    // The browser may have sent keepalives before ChatGPT refused. In
    // that case the HTTP status is already 200. Keep the refusal until
    // postJson returns: curl's write callback can't propagate exceptions.
    if (frame.contains("error")) {
      require(msg.content.empty() && msg.tool_calls.empty() && !done &&
              reason.empty() && !frame.contains("choices"));
      if (matchesError(s, "context_length_exceeded", true)) {
        refusal = 400;
        tooLong = true;
        return;
      }
      require(frame["error"] == "ChatGPT unavailable" &&
              frame["status"].is_number_integer() && frame["status"] >= 400 &&
              frame["status"] < 500);
      refusal = frame["status"].get<long>();
      if (const auto wait = frame.value("retryAfter", json());
          wait.is_number_unsigned())
        retryAfter = static_cast<long>(min<uint64_t>(wait.get<uint64_t>(), 86400));
      return;
    }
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

// webPane.ts omits "title" when the user never saw the page, and reports the
// site's HTTP error in "status". Neither sets isError.
bool wasShown(const json &body) {
  auto title = body.find("title");
  auto status = body.find("status");
  return title != body.end() && title->is_string() &&
         (status == body.end() || !status->is_number() ||
          status->get<double>() < 400);
}

// A redirect chooses the final url and chat text is rendered as markdown, so
// only a plain host[:port] is ever named. Empty when there isn't one.
string plainHost(const string &url) {
  size_t start = url.starts_with("https://")  ? 8
                 : url.starts_with("http://") ? 7
                                              : string::npos;
  if (start == string::npos)
    return {};
  auto host = url.substr(start, url.find_first_of("/?#\\", start) - start);
  if (auto at = host.rfind('@'); at != string::npos)
    host.erase(0, at + 1);
  if (host.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                             "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") !=
      string::npos)
    return {};
  return host;
}

} // namespace

// 408 and 425 mean later, and 409 that something else was in the way.
static bool refuses(long status) {
  return status >= 400 && status < 500 && status != 408 && status != 409 &&
         status != 425;
}

std::string noToolSummaryReply(const common_chat_msg &lastTool) {
  static const string generic = kNothingToAdd;
  if (lastTool.tool_name != "pages__webpane_open")
    return generic;
  auto body = json::parse(lastTool.content, nullptr, false);
  if (!body.is_object() || !wasShown(body))
    return generic;
  auto url = body.find("url");
  if (url == body.end() || !url->is_string())
    return generic;
  auto host = plainHost(url->get<string>());
  return host.empty() ? generic : "Opened " + host + ".";
}

common_chat_msg chatCompletion(const Generation &step,
                               const atomic_bool &stopped, const string &url,
                               const string &model, const string &key,
                               Inference *local, bool background,
                               atomic_bool *omitTemperature,
                               const atomic_bool *left, bool officialOtari) {
  const auto track = officialOtari ? step.otari : nullptr;
  const auto observe = [&](const OtariResponse *facts) noexcept {
    if (track)
      try { (*track)(facts); } catch (...) {} // don't interrupt the answer
  };
  OtariResponse serving;
  ChatPayload payload(step);
  Stream stream;
  stream.on_chunk = step.chunk;
  stream.key = key;
  stream.msg.role = "assistant";
  json request = {{"model", model},
                  {"messages", std::move(payload.messages)},
                  {"temperature", 0},
                  {"stream", true},
                  {"max_tokens", local ? 1024 : step.maxTokens}};
  if (!payload.tools.empty()) {
    request["tools"] = std::move(payload.tools);
    if (step.speakOnly)
      request["tool_choice"] = "none";
  }
  auto line = [&](string part) { stream.line(std::move(part)); };
  if (local)
    local->complete(request.dump(), stopped, line, background);
  else {
    if (omitTemperature && *omitTemperature)
      request.erase("temperature");
    for (;;) {
      string refusal;
      try {
        HttpOptions options;
        options.refusal = &refusal;
        options.left = left;
        // A slow memory judgement must not keep a task waiting indefinitely.
        if (step.session == "memory" || step.session == "memory-turn" ||
            step.session == "memory-behind")
          options.timeoutSeconds = 120;
        if (track) {
          observe(nullptr);
          options.otari = &serving;
        }
        postJson(url, "Bearer " + key, request, &stopped, line, options);
        if (stream.tooLong)
          throw ContextTooLong{};
        if (stream.refusal)
          throw HttpStatus(stream.refusal, false, stream.retryAfter);
        break;
      } catch (const HttpStatus &error) {
        if (error.status == 400 && !stopped) {
          if (error.otariCode && matchesError(refusal, "context_length_exceeded"))
            throw ContextTooLong{};
          if (rejectsTemperature(refusal) && request.erase("temperature"))
            continue;
        }
        if (error.status == 402 && error.otariCode &&
            matchesError(refusal, "insufficient_funds"))
          throw Refused(Refused::Reason::credit);
        if (refuses(error.status))
          throw Refused(error.status == 401   ? Refused::Reason::key
                        : error.status == 429 ? Refused::Reason::limit
                                               : Refused::Reason::model,
                        error.retryAfter);
        throw;
      }
    }
  }
  require(stream.done);
  if (stream.reason == "length") {
    if (step.chunk && !stream.pending.empty())
      step.chunk(stream.pending);
    throw Truncated{};
  }
  require(stream.reason ==
          (stream.msg.tool_calls.empty() ? "stop" : "tool_calls"));
  // A local model can stop immediately after a tool response. Never
  // retry an action just to generate a final message.
  if (stream.msg.content.empty() && stream.msg.tool_calls.empty()) {
    if (!local)
      throw EmptyReply();
    require(!step.messages.empty() && step.messages.back().role == "tool");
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
  if (omitTemperature && !request.contains("temperature"))
    *omitTemperature = true;
  if (track && !stopped && !(left && *left)) {
    if (serving.provider.find(key) != string::npos)
      serving = {};
    observe(&serving);
  }
  return stream.msg;
}
