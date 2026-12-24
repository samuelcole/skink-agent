// Script generation only, like fixtures/tasks.cpp: production session, tool
// and search code with a model that says exactly what the test wrote.
// SKINK_TEST_SCRIPT is a JSON list of replies, {"text": …} or {"tool": …,
// "args": …}, used in order. "pieces" sends the text a few letters at a time,
// as a real model does, and "fails" breaks off without a reply. Each request
// the model got is appended to SKINK_TEST_REQUESTS, one JSON object per line.
// SKINK_TEST_ONLINE makes it stand in for an online model.
#include "providers/completion.h"
#include "providers/provider.h"
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>
using namespace std;
using json = nlohmann::json;
class Scripted final : public Provider {
  json script;
  size_t next = 0;

public:
  Scripted(const string &root, const atomic_bool &stop)
      : Provider(getenv("SKINK_TEST_ONLINE") ? "gateway-fixture" : "native",
                 "fixture", root, stop) {
    ifstream(getenv("SKINK_TEST_SCRIPT")) >> script;
  }
  string start() override { return "fixture"; }
  common_chat_msg generate(const Generation &step) override {
    // Asked to look at its answer again, it repeats it, unless the script says
    // what it does then. Only then is the request recorded.
    const auto &last = step.messages.back();
    if (last.role == "user" && last.content.find("nowhere on the page") != string::npos &&
        !(next < script.size() && script.at(next).contains("again"))) {
      common_chat_msg same;
      same.role = "assistant";
      same.content = step.messages.at(step.messages.size() - 2).content;
      return same;
    }
    json seen = {{"messages", json::array()}, {"tools", json::array()}};
    for (const auto &m : step.messages)
      seen["messages"].push_back({{"role", m.role}, {"content", m.content}});
    for (const auto &t : step.tools)
      seen["tools"].push_back(t.name);
    seen["speakOnly"] = step.speakOnly;
    ofstream(getenv("SKINK_TEST_REQUESTS"), ios::app) << seen.dump() << "\n";
    const json turn = next < script.size() ? script.at(next++) : json{{"text", "Out of script."}};
    if (turn.contains("fails"))
      throw runtime_error("Invalid or interrupted response");
    common_chat_msg reply;
    reply.role = "assistant";
    if (turn.contains("tool")) {
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-" + to_string(next);
      call.name = turn.at("tool");
      call.arguments = turn.at("args").dump();
    }
    if (turn.contains("text")) {
      reply.content = turn.at("text");
    }
    // As chatCompletion() treats a local model's empty reply.
    if (reply.content.empty() && reply.tool_calls.empty()) {
      if (step.messages.back().role != "tool")
        throw runtime_error("Invalid or interrupted response");
      reply.content = noToolSummaryReply(step.messages.back());
    }
    if (step.chunk && !reply.content.empty()) {
      const size_t piece = turn.contains("pieces") ? 4 : reply.content.size();
      for (size_t at = 0; at < reply.content.size(); at += piece)
        step.chunk(reply.content.substr(at, piece));
    }
    return reply;
  }
};
unique_ptr<Provider> selectProvider(const string &, const string &root,
                                    const atomic_bool &stop) {
  return make_unique<Scripted>(root, stop);
}
