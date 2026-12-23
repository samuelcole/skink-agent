// Script generation only. Use the production session, store, MCP and ACP
// code, exactly like fixtures/memory.cpp: a deterministic local provider so
// permission timing (allow/deny/cancel) is exact, instead of depending on a
// small real model's own, less predictable tool-calling.
#include "providers/provider.h"
#include <cstdio>
#include <cstdlib>
#include <nlohmann/json.hpp>
using namespace std;
// A short text before a tool call is held back, so what this model says first
// is long enough to be shown.
static const string kLong(200, '.');
// The "text" argument a point-please/point-chain-please turn sends, for a
// test to compare against whatever the browser echoes back.
static const string kPointText = "The exact line that answers the question.";
static const string kLongPointText(2001, 'A');
class Scripted final : public Provider {
public:
  Scripted(const string &root, const atomic_bool &stop)
      : Provider("native", "fixture", root, stop) {}
  string start() override { return "fixture"; }
  common_chat_msg generate(const Generation &step) override {
    common_chat_msg reply;
    reply.role = "assistant";
    const auto &last = step.messages.back();
    // The original request, even once "last" is a later tool result: only
    // "point-chain-please" chains a second tool call onto a search's result.
    string firstUser;
    for (auto &m : step.messages)
      if (m.role == "user") {
        firstUser = m.content;
        break;
      }
    if (last.role == "tool") {
      if (firstUser.find("point-chain-please") != string::npos &&
          last.tool_name == "pages__test_page__search") {
        // Chains on regardless of the search's own outcome: a denied
        // search must still leave the point call denied too (both share
        // one turn's "denied" flag), not skipped entirely.
        auto &call = reply.tool_calls.emplace_back();
        call.id = "call-2";
        call.name = "pages__webpane_point";
        call.arguments = nlohmann::json{{"text", kPointText}}.dump();
        return reply;
      }
      reply.content =
          last.content == "Denied. Do not retry." ? "Can't search." : "Found it.";
      if (step.chunk)
        step.chunk(reply.content);
      return reply;
    }
    if (last.role == "user" && !step.tools.empty() &&
        last.content.find("point-chain-please") != string::npos) {
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-1";
      call.name = "pages__test_page__search";
      call.arguments = R"({"q":"x"})";
      return reply;
    }
    if (last.role == "user" && !step.tools.empty() &&
        last.content.find("point-long-please") != string::npos) {
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-1";
      call.name = "pages__webpane_point";
      call.arguments = nlohmann::json{{"text", kLongPointText}}.dump();
      return reply;
    }
    if (last.role == "user" && !step.tools.empty() &&
        last.content.find("point-please") != string::npos) {
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-1";
      call.name = "pages__webpane_point";
      call.arguments = nlohmann::json{{"text", kPointText}}.dump();
      return reply;
    }
    if (last.role == "user" && !step.tools.empty() &&
        last.content.find("search-please") != string::npos) {
      if (step.chunk)
        step.chunk(kLong + "Looking that up...");
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-1";
      call.name = "pages__test_page__search";
      call.arguments = R"({"q":"x"})";
      return reply;
    }
    // Same as "search-please", but streamed as several separate chunks
    // (never coalesced live, the way "search-please" above already is in
    // one call), so a test can land a mid-turn session/load between two
    // of them: the exact race atomic replay (C1) guards against. Between
    // each pair of chunks, if SKINK_TEST_STREAM_GATE names a FIFO, block
    // until the test opens it for writing and sends one byte: a
    // deterministic rendezvous, not a sleep, so the test can land the
    // load exactly between two specific chunks every time.
    if (last.role == "user" && !step.tools.empty() &&
        last.content.find("stream-please") != string::npos) {
      const char *gate = getenv("SKINK_TEST_STREAM_GATE");
      const string pieces[] = {kLong + "Looking ", "that ", "up..."};
      for (size_t i = 0; i < 3; ++i) {
        if (step.chunk)
          step.chunk(pieces[i]);
        if (gate && i + 1 < 3) {
          if (FILE *f = fopen(gate, "r")) {
            fgetc(f);
            fclose(f);
          }
        }
      }
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-1";
      call.name = "pages__test_page__search";
      call.arguments = R"({"q":"x"})";
      return reply;
    }
    reply.content = "OK";
    if (step.chunk)
      step.chunk(reply.content);
    return reply;
  }
};
unique_ptr<Provider> selectProvider(const string &, const string &root,
                                    const atomic_bool &stop) {
  return make_unique<Scripted>(root, stop);
}
