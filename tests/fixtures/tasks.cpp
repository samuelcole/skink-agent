// Script generation only. Use the production session, store, MCP and ACP
// code, exactly like fixtures/memory.cpp: a deterministic local provider so
// permission timing (allow/deny/cancel) is exact, instead of depending on a
// small real model's own, less predictable tool-calling.
#include "providers/provider.h"
#include "storage/items.h"
#include "platform/platform.h"
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <thread>
using namespace std;
// A short text before a tool call is held back, so what this model says first
// is long enough to be shown.
static const string kLong(200, '.');
// The "text" argument a point-please/point-chain-please turn sends, for a
// test to compare against whatever the browser echoes back.
static const string kPointText = "The exact line that answers the question.";
static const string kLongPointText(8001, 'A');
static void waitFor(const string &file) {
  for (int tries = 0; tries < 2000 && !filesystem::exists(file); ++tries)
    this_thread::sleep_for(10ms);
}
class Scripted final : public Provider {
public:
  Scripted(const string &root, const atomic_bool &stop)
      : Provider("native", "fixture", root, stop) {}
  string start() override { return "fixture"; }
  common_chat_msg generate(const Generation &step) override {
    common_chat_msg reply;
    reply.role = "assistant";
    const auto &last = step.messages.back();
    if (const auto *path = getenv("SKINK_TEST_SYSTEM_PROMPT")) {
      if (step.messages.front().role == "system")
        ofstream(path) << step.messages.front().content << '\n' << last.content;
      else if (last.content.starts_with("An assistant was cut short") ||
               last.content.starts_with("A user asked an assistant:") ||
               last.content.starts_with("A user told an assistant to carry on")) {
        common_chat_msg judgment;
        judgment.role = "assistant";
        judgment.content = last.content.starts_with("An assistant was cut short") ? "yes" : "no";
        return judgment;
      }
    }
    // Only room for the system and the original question. A quick control
    // must still replan; a silent answer's extra reminder cannot fit.
    for (const auto &message : step.messages) {
      if (message.content.find("tiny-context") == string::npos)
        continue;
      if (step.messages.size() > 2)
        throw ContextTooLong{};
      if (last.content.find("silent") != string::npos)
        return reply;
    }
    // This turn's own request, even once "last" is a later tool result,
    // and even in a later turn with earlier ones still in history: only
    // "point-chain-please" chains a second tool call onto a search's result.
    string thisTurn;
    for (auto it = step.messages.rbegin(); it != step.messages.rend(); ++it)
      if (it->role == "user") {
        thisTurn = it->content;
        break;
      }
    // Answers once the test makes this file, whatever the agent is doing.
    if (thisTurn.find("gate-please") != string::npos) {
      const string gate = getenv("SKINK_TEST_GATE");
      ofstream(gate + ".reached") << "began";
      waitFor(gate);
    }
    if (last.role == "tool") {
      if (thisTurn.find("point-chain-please") != string::npos &&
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
      // A rendezvous (SKINK_TEST_POINT_GATE), not a sleep, so a test can
      // land a mid-turn session/load exactly once a point call's own
      // tool_call_update is already logged and sent, but before this
      // turn's own final reply and idle status.
      if (last.tool_name == "pages__webpane_point")
        if (const char *gate = getenv("SKINK_TEST_POINT_GATE"))
          if (FILE *f = fopen(gate, "r")) {
            fgetc(f);
            fclose(f);
          }
      reply.content =
          last.content == "Denied. Do not retry." ||
                  last.content.starts_with("Not done: the user didn't answer")
              ? "Can't search." : "Found it.";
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
        last.content.find("other-tool-please") != string::npos) {
      // Sends the same "text" a webpane_point call would, from a tool
      // that isn't one, so only the tool's name can reject the passage.
      auto &call = reply.tool_calls.emplace_back();
      call.id = "call-1";
      call.name = "pages__webpane_act";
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
    // Answers only once it's stopped, as a model that is still thinking. Adds
    // a line to SKINK_TEST_THINKING as it begins.
    if (last.content.find("wait-please") != string::npos) {
      const auto &stop = step.stop ? *step.stop : stopped;
      if (const char *log = getenv("SKINK_TEST_THINKING"))
        ofstream(log, ios::app) << "began\n";
      while (!stop)
        this_thread::sleep_for(chrono::milliseconds(5));
      throw runtime_error("stopped");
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
  Removal::checkpoint = [](const char *point) {
    // The first to find an unfinished removal.
    static atomic_bool found = false;
    if (const char *pause = getenv("SKINK_TEST_UNDO_PAUSE");
        pause && string(point) == "unfinished" && !found.exchange(true)) {
      ofstream(string(pause) + ".reached") << point;
      waitFor(pause);
    }
    if (const char *pause = getenv("SKINK_TEST_REMOVAL_PAUSE");
        pause && string(point) == "staged") {
      ofstream(string(pause) + ".reached") << point;
      waitFor(pause);
    }
    const char *crash = getenv("SKINK_TEST_REMOVAL_CRASH");
    if (!crash)
      return;
    if (string(point) == crash)
      std::_Exit(73);
    // The publish and both immediate attempts at undo run out of space.
    // The next request can recover, without restarting the provider.
    static int failures = 3;
    if (string(crash) == "full" && failures &&
        (string(point) == "before" || string(point) == "undo")) {
      --failures;
      throw NoSpace();
    }
    // The same, but refused, and at the next request too.
    static int refusals = 4;
    if (string(crash) == "refused" && refusals &&
        (string(point) == "before" || string(point) == "undo")) {
      --refusals;
      throw runtime_error("refused");
    }
  };
  if (getenv("SKINK_TEST_SECOND_STORE"))
    return make_unique<Scripted>(root + "/second", stop);
  return make_unique<Scripted>(root, stop);
}
