// Script generation only. Use the production session, store, MCP and ACP code.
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
    if (step.messages.back().role == "user" && !step.tools.empty()) {
      for (auto id : {"first", "second"}) {
        auto &call = reply.tool_calls.emplace_back();
        call.id = id;
        call.name = "pages__webpane_open";
        call.arguments = R"({"url":"https://example.invalid/"})";
      }
    } else {
      reply.content = "OK";
      if (step.chunk)
        step.chunk(reply.content);
    }
    return reply;
  }
};
unique_ptr<Provider> selectProvider(const string &, const string &root,
                                    const atomic_bool &stop) {
  return make_unique<Scripted>(root, stop);
}
