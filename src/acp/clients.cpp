#include "acp/clients.h"
#include <algorithm>
#include <iostream>
#include <optional>
using namespace std;
using json = nlohmann::json;

namespace {
thread_local optional<uint64_t> only;

json pick(const json &from, initializer_list<const char *> names) {
  json kept = json::object();
  if (from.is_object())
    for (const char *name : names)
      if (from.contains(name))
        kept[name] = from.at(name);
  return kept;
}

// Someone's words, or the AI's. Nothing else a message can hold is passed on.
optional<json> wordsIn(const json &update) {
  const json content = update.value("content", json());
  if (!content.is_object() || content.value("type", json()) != "text" ||
      !content.contains("text"))
    return nullopt;
  return json{{"sessionUpdate", update.at("sessionUpdate")},
              {"content", pick(content, {"type", "text"})}};
}

// A step as it's shown while Skink works, in Skink's own words.
json stepIn(const json &update) {
  json kept = pick(update, {"sessionUpdate", "toolCallId", "status"});
  if (const auto step = update.value("/_meta/skink/step"_json_pointer, json());
      step.is_string())
    kept["_meta"]["skink"]["step"] = step;
  return kept;
}

// A question that can be answered there, as it's put to the person. The names
// of what would be pressed are the page's own: without them nobody could tell
// what they say yes to.
json stepsAsked(const json &ask) {
  json steps = json::array();
  for (const auto &step : ask.at("steps")) {
    json one = pick(step, {"do", "text", "key"});
    one["page"] = pick(step.value("page", json()), {"role", "name", "under", "alike",
                                         "nth", "near", "holds", "empty"});
    one["browser"] = pick(step.at("browser"), {"alwaysAsks"});
    one["agent"] = pick(step.at("agent"), {"effect"});
    steps.push_back(std::move(one));
  }
  return {{"kind", ask.at("kind")},
          {"browser", pick(ask.value("browser", json()), {"origin"})},
          {"steps", std::move(steps)}};
}
} // namespace

Clients::Only::Only(uint64_t client) { only = client; }
Clients::Only::~Only() { only.reset(); }

bool Clients::allowed(json &message) {
  const json params = message.value("params", json::object());
  if (!message.contains("method")) {
    // An answer. serve() checks which question it may be for.
    const json result = message.value("result", json());
    if (message.contains("error") || !result.is_object() ||
        result.value("/outcome/outcome"_json_pointer, json()) != "selected")
      return false;
    const auto option = result.value("/outcome/optionId"_json_pointer, json());
    if (option != "allow" && option != "deny")
      return false;
    message = pick(message, {"jsonrpc", "id"});
    message["result"] = pick(result, {"outcome"});
    return true;
  }
  if (!message.at("method").is_string() || !params.is_object())
    return false;
  const string method = message.at("method");
  json kept;
  if (method == "initialize")
    kept = pick(params, {"protocolVersion"});
  else if (method == "session/list")
    kept = pick(params, {"cursor"});
  else if (method == "session/load") {
    kept = pick(params, {"sessionId"}); // the agent knows its folder
    // The page server is the window's to name.
    kept["mcpServers"] = json::array();
  } else if (method == "session/cancel" || method == "session/close")
    kept = pick(params, {"sessionId"});
  else if (method == "session/prompt") {
    kept = pick(params, {"sessionId", "prompt"});
    if (!kept.contains("prompt") || !kept.at("prompt").is_array())
      return false;
    for (const auto &part : kept.at("prompt"))
      if (!part.is_object() || part.value("type", json()) != "text")
        return false;
  } else if (method == "skink/items") {
    // Reading the list, not changing it.
    if (params.contains("action"))
      return false;
    kept = params;
  } else
    return false;
  message["params"] = std::move(kept);
  return true;
}

bool Clients::ordinary(const json &question) {
  try {
    const auto &ask =
        question.at("/params/toolCall/_meta/skink/ask"_json_pointer);
    const auto &steps = ask.at("steps");
    return ask.at("kind") == "actions" && steps.is_array() && !steps.empty() &&
           ranges::all_of(steps, [](const json &step) {
             const auto &reasons = step.at("browser").at("alwaysAsks");
             return step.at("agent").at("effect") == "none" &&
                    reasons.is_array() && reasons.empty();
           });
  } catch (const json::exception &) {
    return false;
  }
}

optional<json> Clients::forGuest(const json &message) {
  const string method = message.at("method");
  const json &params = message.at("params");
  json kept = pick(params, {"sessionId"});
  if (method == "session/update") {
    const json &update = params.at("update");
    const string kind = update.at("sessionUpdate");
    if (kind == "user_message_chunk" || kind == "agent_message_chunk") {
      auto said = wordsIn(update);
      if (!said)
        return nullopt;
      // siteError() quotes the page's raw error as an assistant reply.
      // Both replay and live updates go through this projection.
      auto &text = (*said)["content"]["text"];
      if (kind == "agent_message_chunk" && text.is_string() &&
          text.get_ref<const string &>().find("Skink got this error: \"") != string::npos)
        text = "The page tool failed.";
      kept["update"] = std::move(*said);
    } else if (kind == "tool_call" || kind == "tool_call_update")
      kept["update"] = stepIn(update);
    else
      return nullopt;
  } else if (method == "_skink/task") {
    const json &task = params.at("task");
    kept["task"] = pick(task, {"status", "stopReason"});
    if (task.contains("waiting"))
      kept["task"]["waiting"] = true;
  } else if (method == "session/request_permission") {
    kept["options"] = params.at("options");
    kept["toolCall"] = pick(params.at("toolCall"), {"toolCallId"});
    if (ordinary(message))
      kept["toolCall"]["_meta"]["skink"]["ask"] = stepsAsked(
          params.at("/toolCall/_meta/skink/ask"_json_pointer));
    else // so that it can say where the question is answered
      kept["_meta"]["skink"]["atTheComputer"] = true;
  } else
    // Between the agent and the window: _skink/recalled, say, asks it to keep
    // memories off pages.
    return nullopt;
  json out = pick(message, {"jsonrpc", "id", "method"});
  out["params"] = std::move(kept);
  return out;
}

json Clients::answered(const string &method, const json &reply) {
  json out = pick(reply, {"jsonrpc", "id"});
  if (reply.contains("error")) {
    const json &error = reply.at("error");
    out["error"] = pick(error, {"code", "message"});
    if (error.contains("data"))
      out["error"]["data"] =
          pick(error.at("data"), {"reason", "message", "closed"});
    return out;
  }
  const json result = reply.value("result", json());
  json kept = json::object();
  if (method == "initialize")
    kept = pick(result, {"protocolVersion", "agentInfo", "agentCapabilities"});
  else if (method == "session/list") {
    kept["sessions"] = json::array();
    for (const auto &one : result.at("sessions")) {
      json row = pick(one, {"sessionId", "title", "updatedAt"});
      row["_meta"] = pick(one.value("_meta", json()), {"status"});
      kept["sessions"].push_back(std::move(row));
    }
  } else if (method == "skink/items") {
    kept["items"] = json::array();
    for (const auto &one : result.at("items"))
      kept["items"].push_back(pick(
          one, {"identifier", "state", "text", "url", "sessionId", "status"}));
  } else if (method == "session/prompt" &&
             result.value("/_meta/skink/sent"_json_pointer, json()) == true)
    kept["_meta"]["skink"]["sent"] = true;
  out["result"] = std::move(kept);
  return out;
}

Clients::Clients(const string &path)
    : listener(path, [this](uint64_t client, optional<string> line) {
        arrive(client, std::move(line));
      }) {}

// Once next() has been called, it's called until stdin is closed.
Clients::~Clients() {
  if (input.joinable())
    input.join();
}

void Clients::arrive(uint64_t client, optional<string> line) {
  {
    lock_guard lock(arrivals);
    waiting.push_back({client, std::move(line)});
  }
  arrived.notify_one();
}

bool Clients::next(Request &request) {
  if (!input.joinable())
    input = thread([this] {
      string line;
      while (getline(cin, line))
        arrive(launcher, line);
      arrive(launcher, nullopt);
    });
  while (true) {
    Arrival arrival;
    {
      unique_lock lock(arrivals);
      arrived.wait(lock, [this] { return !waiting.empty(); });
      arrival = std::move(waiting.front());
      waiting.pop_front();
    }
    if (arrival.client == launcher && !arrival.line)
      return false;
    if (admit(arrival, request))
      return true;
  }
}

void Clients::expect(string key) {
  // Short ones could be guessed.
  if (secret.empty() && key.size() >= 32)
    secret = std::move(key);
}

bool Clients::joins(uint64_t client, const json &message) {
  if (joined.contains(client))
    return true;
  if (secret.empty() || message.value("method", json()) != "initialize" ||
      message.value("/params/_meta/skink/key"_json_pointer, json()) != secret)
    return false;
  const auto phone = message.value("/params/_meta/skink/phoneId"_json_pointer, json(""));
  if (!phone.is_string() || phone.get_ref<const string &>().size() > 128)
    return false;
  joined.emplace(client, phone.get<string>());
  return true;
}

bool Clients::admit(Arrival &arrival, Request &request) {
  const auto client = arrival.client;
  if (!arrival.line) {
    joined.erase(client);
    lock_guard lock(guard);
    following.erase(client);
    return false;
  }
  auto message = json::parse(*arrival.line, nullptr, false);
  if (!message.is_object())
    return false;
  const json id = message.value("id", json());
  if (!id.is_null() && !id.is_string() && !id.is_number())
    return false;
  if (client != launcher) {
    if (!joins(client, message) || !allowed(message)) {
      if (!id.is_null())
        refuse(client, id, -32601);
      return false;
    }
    // An array is not a JSON-RPC ID. This tag can't collide with a real
    // request, and is removed before writing to either transport.
    if (message.contains("method") && !id.is_null())
      message["id"] = json::array({client, id, message.at("method")});
  }
  request = {client, std::move(message)};
  return true;
}

void Clients::refuse(uint64_t client, const json &id, int code) {
  listener.send(client, json{{"jsonrpc", "2.0"},
                             {"id", id},
                             {"error",
                              {{"code", code},
                               {"message", "Not available to this client"}}}}
                            .dump());
}

void Clients::send(const json &message) {
  lock_guard lock(guard);
  const string line = message.dump();
  if (!message.contains("method")) {
    const auto &id = message.at("id");
    if (id.is_array()) {
      auto reply = answered(id.at(2), message);
      reply["id"] = id.at(1);
      listener.send(id.at(0), reply.dump());
      return;
    }
    cout << line << endl;
    return;
  }
  if (!only || *only == launcher)
    cout << line << endl;
  if (following.empty())
    return;
  const auto kept = forGuest(message);
  if (!kept)
    return;
  const string chat = message.at("params").at("sessionId");
  const string theirs = kept->dump();
  for (const auto &[client, chats] : following)
    if (chats.contains(chat) && (!only || *only == client))
      listener.send(client, theirs);
}

bool Clients::follows(uint64_t client, const string &chat) {
  lock_guard lock(guard);
  const auto found = following.find(client);
  return client == launcher ||
         (found != following.end() && found->second.contains(chat));
}

void Clients::follow(const string &chat) {
  if (!only || *only == launcher)
    return;
  lock_guard lock(guard);
  following[*only].insert(chat);
}

void Clients::unfollow(uint64_t client, const string &chat) {
  lock_guard lock(guard);
  if (const auto found = following.find(client); found != following.end())
    found->second.erase(chat);
}
