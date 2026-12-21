// Script generation only. Use the production session, store, MCP and ACP
// code, exactly like fixtures/memory.cpp: a deterministic local provider so
// permission timing (allow/deny/cancel) is exact, instead of depending on a
// small real model's own, less predictable tool-calling.
#include "providers/provider.h"
using namespace std;
class Scripted final : public Provider {
public:
  Scripted(const string &root, const atomic_bool &stop)
      : Provider("native", "fixture", root, stop) {}
  string start() override { return "fixture"; }
  common_chat_msg generate(const Generation &step) override {
    common_chat_msg reply;
    reply.role = "assistant";
    const auto &last = step.messages.back();
    if (last.role == "tool") {
      reply.content =
          last.content == "Denied. Do not retry." ? "Can't search." : "Found it.";
      if (step.chunk)
        step.chunk(reply.content);
      return reply;
    }
    if (last.role == "user" && !step.tools.empty() &&
        last.content.find("search-please") != string::npos) {
      if (step.chunk)
        step.chunk("Looking that up...");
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
