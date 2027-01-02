// Script generation only, like fixtures/tasks.cpp: production session, tool
// and search code with a model that says exactly what the test wrote.
// SKINK_TEST_SCRIPT is a JSON list of replies, {"text": …} or {"tool": …,
// "args": …}, used in order. "also" is a second such call in the same reply. "pieces" sends the text a few letters at a time,
// as a real model does, "cut" ends it at the length limit, and "fails" breaks off without a reply. Each request
// the model got is appended to SKINK_TEST_REQUESTS, one JSON object per line.
// SKINK_TEST_ONLINE makes it stand in for an online model.
#include "providers/completion.h"
#include "providers/provider.h"
#include <cstdlib>
#include <fstream>
#include <thread>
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
    json seen = {{"messages", json::array()}, {"tools", json::array()}};
    for (const auto &m : step.messages)
      seen["messages"].push_back({{"role", m.role}, {"content", m.content}});
    for (const auto &t : step.tools)
      seen["tools"].push_back(t.name), seen["about"][t.name] = t.description;
    // All that goes with them: the calls so far, and every tool as it's described.
    seen["rest"] = json::array();
    for (const auto &m : step.messages)
      for (const auto &t : m.tool_calls)
        seen["rest"].push_back({t.name, t.arguments});
    for (const auto &t : step.tools)
      seen["rest"].push_back({t.name, t.description, t.parameters});
    seen["speakOnly"] = step.speakOnly;
    // The rest of each message, in the same order: the IDs that pair a call with
    // its result. Not its words again, so two requests still differ only there.
    seen["beside"] = json::array();
    for (const auto &m : step.messages) {
      json calls = json::array();
      for (const auto &t : m.tool_calls)
        calls.push_back({{"id", t.id}, {"name", t.name}, {"arguments", t.arguments}});
      seen["beside"].push_back({{"calls", calls}, {"tool_call_id", m.tool_call_id},
                                {"tool_name", m.tool_name},
                                {"reasoning_content", m.reasoning_content}});
    }
    seen["maxTokens"] = step.maxTokens;
    ofstream(getenv("SKINK_TEST_REQUESTS"), ios::app) << seen.dump() << "\n";
    const json turn = next < script.size() ? script.at(next++) : json{{"text", "Out of script."}};
    if (turn.contains("full"))
      throw ContextTooLong{};
    if (turn.contains("fails"))
      throw runtime_error("Invalid or interrupted response");
    // A busy machine: no answer until the step is ended, or half a minute.
    // A reply already in flight can still reach the caller after cancellation.
    if (turn.contains("replyAfterMs"))
      this_thread::sleep_for(chrono::milliseconds(turn.at("replyAfterMs").get<int>()));
    if (turn.contains("slow"))
      for (int n = 0; n < 1500 && !(step.stop && *step.stop); ++n)
        this_thread::sleep_for(chrono::milliseconds(20));
    if (turn.contains("slow") && step.stop && *step.stop) {
      ofstream(string(getenv("SKINK_TEST_REQUESTS")) + ".stopped", ios::app) << seen["messages"].back()["content"].dump() << "\n";
      throw runtime_error("Stopped");
    }
    common_chat_msg reply;
    reply.role = "assistant";
    if (turn.contains("tool")) {
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-" + to_string(next);
      call.name = turn.at("tool");
      call.arguments = turn.at("args").dump();
      if (turn.contains("also")) {
        auto &second = reply.tool_calls.emplace_back();
        second.id = "also-" + to_string(next);
        second.name = turn.at("also").at("tool");
        const auto &also = turn.at("also");
        second.arguments = also.value("raw", also.at("args").dump());
      }
    }
    if (turn.contains("text")) {
      reply.content = turn.at("text");
    }
    if (turn.contains("cut") && reply.content.empty())
      throw Truncated{};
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
    if (turn.contains("cut"))
      throw Truncated{};
    return reply;
  }
};
unique_ptr<Provider> selectProvider(const string &, const string &root,
                                    const atomic_bool &stop) {
  return make_unique<Scripted>(root, stop);
}
