// Script generation only. Use the production session, store, MCP and ACP code.
// A user message ending in "CALL [{"name":…,"arguments":{…}},…]" makes exactly
// those calls, one model step each. One ending in "SHOW" or "REPORT_PROMPT"
// gets back the whole user message the model was sent, hint() and recalled
// text included, and so does one about a step that was left to the person,
// unless it says REDO: then the calls are made again. Any other message opens a
// page twice. A yes-or-no question gets "No.", or something else for a button
// called Remove, Hm or Broken. With TELL in it, a CALL message ends with the last tool's result.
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
    size_t user = step.messages.size();
    while (user > 0 && step.messages[user - 1].role != "user")
      --user;
    const string words = user ? step.messages[user - 1].content : "";
    if (words.ends_with("yes or no.")) { // see yesOrNo(): asked about one button
      if (words.find("\"Broken\"") != string::npos)
        throw runtime_error("no answer");
      reply.content = words.find("\"Remove\"") != string::npos  ? "Yes."
                      : words.find("\"Hm\"") != string::npos   ? "No, unless it saves."
                                                             : "No.";
    } else if (words.ends_with("REPORT_PROMPT") || words.ends_with("SHOW") ||
        (words.find("[You left this step") != string::npos &&
         words.find("REDO") == string::npos)) {
      reply.content = words;
      if (step.chunk)
        step.chunk(reply.content);
    } else if (const auto at = words.rfind("CALL ["); at != string::npos) {
      const auto script = nlohmann::json::parse(words.substr(at + 5));
      size_t done = 0;
      for (size_t i = user; i < step.messages.size(); ++i)
        done += step.messages[i].role == "tool";
      if (done < script.size()) {
        auto &call = reply.tool_calls.emplace_back();
        call.id = "scripted-" + to_string(done);
        call.name = script[done].at("name");
        call.arguments = script[done].at("arguments").dump();
      } else {
        // TELL: what the last tool gave the model, with Skink's own notes.
        reply.content = words.find("TELL") != string::npos
                            ? step.messages.back().content
                            : "OK";
        if (step.chunk)
          step.chunk(reply.content);
      }
    } else if (step.messages.back().role == "user" && !step.tools.empty()) {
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
