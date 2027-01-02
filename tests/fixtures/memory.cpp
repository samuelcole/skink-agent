// Script generation only. Use the production session, store, MCP and ACP code.
// A user message ending in "CALL [{"name":…,"arguments":{…}},…]" makes exactly
// those calls, one model step each. One ending in "SHOW" or "REPORT_PROMPT"
// gets back the whole user message the model was sent, hint() and recalled
// text included, and so does one about a step that was left to the person,
// unless it says REDO: then the calls are made again. With TELL in it, a CALL
// message ends with the last tool's result. A yes-or-no question about a button
// gets "No.", or something else for one called Remove, Hm or Broken. One about a
// message that holds "FROM BEFORE" gets "yes", unless it's whether they're still
// on the same request and one holds "NEW SUBJECT". A request
// with "WAIT FOR STOP" anywhere in the user message, also in a question about
// it, gets no answer until it's ended: by Stop, or by that question's own time
// limit. Asked by the memory service whether to keep a message, it says yes, as
// typed, and that each word starting with "secret-" is a password. Any other
// message opens a page twice.
#include "providers/provider.h"
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <thread>
using namespace std;
class Scripted final : public Provider {
public:
  Scripted(const string &id, const string &root, const atomic_bool &stop)
      : Provider(id, "fixture", root, stop) {}
  string start() override { return "fixture"; }
  common_chat_msg generate(const Generation &step) override {
    common_chat_msg reply;
    reply.role = "assistant";
    size_t user = step.messages.size();
    while (user > 0 && step.messages[user - 1].role != "user")
      --user;
    const string words = user ? step.messages[user - 1].content : "";
    if (words.find("WAIT FOR STOP") != string::npos) {
      while (!stopped && !(step.stop && *step.stop))
        this_thread::sleep_for(chrono::milliseconds(20));
      throw runtime_error("Stopped");
    }
    if (words.find("LOOK ASKS") != string::npos) {
      reply.content = "It's a recipe. Shall I go on?";
      return reply;
    }
    if ((words.find("still talking about the same request?") != string::npos &&
         words.find("NEW SUBJECT") != string::npos) ||
        (words.find("carry on with that request?") != string::npos &&
         words.find("The stuffed one") != string::npos)) {
      reply.content = "no";
      return reply;
    }
    // Asked what to save about a site: a tool, if it may.
    if (words.find("second time these steps worked") != string::npos) {
      reply.content = "nothing";
      for (const auto &tool : step.tools)
        if (tool.name == "pages__webpane_tool_save") {
          auto &call = reply.tool_calls.emplace_back();
          call.id = "saved";
          call.name = tool.name;
          call.arguments = nlohmann::json{
              {"name", "reserve_item"},
              {"description", "Reserves an item in the shop."},
              {"code", "return {left: reserve(input.what, input.count), visitor: await (await fetch(\"/seen\")).text()};"},
              {"inputSchema", {{"type", "object"}, {"properties", {{"what", {{"type", "string"}}}, {"count", {{"type", "integer"}}}}}}}}.dump();
          reply.content.clear();
        }
      return reply;
    }
    if (words.ends_with("Answer with one word, yes or no.") &&
        words.find("FROM BEFORE") != string::npos) {
      reply.content = "yes";
      return reply;
    }
    if (step.messages.front().content.find(
            "You decide whether a message a person typed") != string::npos) {
      auto secrets = nlohmann::json::array();
      static const regex secret(R"(\bsecret-\w+)");
      for (sregex_iterator it(words.begin(), words.end(), secret), end; it != end;
           ++it)
        secrets.push_back(it->str());
      reply.content = nlohmann::json{{"keep", true},
                                     {"facts", nlohmann::json::array()},
                                     {"secrets", secrets}}
                          .dump();
      return reply;
    }
    if (words.ends_with("yes or no.")) { // see yesOrNo(): asked about one button
      if (words.find("\"Broken\"") != string::npos)
        throw runtime_error("no answer");
      if (words.find("Should we keep this sentence?") != string::npos) {
        const bool fact = words.find("\"The cheapest is the oak lamp at $9.50.\"") != string::npos ||
                          (words.find("\"The library saved your list.\"") != string::npos &&
                           words.find("Later site result: \"The library saved your list.") != string::npos);
        reply.content = fact ? "Yes." : "No.";
        return reply;
      }
      if (words.find("rather than a question?") != string::npos) {
        reply.content = words.find("PLEASE DO") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("anything besides that search?") != string::npos) {
        reply.content = words.find("AND RESERVE") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("besides searching and telling") != string::npos) {
        // Their request holds the script, so only what the answer says counts.
        const auto said = words.substr(min(words.size(), words.find("assistant answered: ")));
        reply.content = said.find("NOT SURE") != string::npos   ? "Perhaps."
                        : said.find("RESERVED") != string::npos ? "Yes."
                                                                : "No.";
        return reply;
      }
      if (words.find("Is the user saying yes to what the assistant said about") != string::npos) {
        reply.content = words.find("like me to press Next?") != string::npos &&
                                (words.find("SOUNDS GOOD") != string::npos ||
                                 words.find("MAKE A TABLE") != string::npos)
                            ? "Yes."
                            : "No.";
        return reply;
      }
      if (words.find("Is that only a go-ahead") != string::npos) {
        reply.content = words.find("SOUNDS GOOD") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("instead of only answering in words?") != string::npos) {
        reply.content = words.find("SWAP OUT") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("Does the answer claim that the assistant did") != string::npos) {
        reply.content = words.find("IS GONE") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("say that this was done?") != string::npos) {
        reply.content = words.find("answered: \"OK\"") != string::npos ||
                                words.find("RESERVED") != string::npos
                            ? "Yes."
                            : "No.";
        return reply;
      }
      if (words.find("to be pressed after all?") != string::npos) {
        reply.content = words.find("AFTER ALL PLEASE") != string::npos ? "Yes."
                        : words.find("Thanks!") != string::npos        ? "No, they're only saying thanks."
                        : words.find("NOT SURE") != string::npos       ? "Perhaps."
                                                                       : "No.";
        return reply;
      }
      if (words.find("a step in doing what the user wants?") != string::npos) {
        reply.content = words.find("\"Something else\"") != string::npos ? "No." : "Yes.";
        return reply;
      }
      // "keep going" means go on; it corrects nothing and asks for no more.
      const bool goesOn = words.find("keep going") != string::npos &&
                          words.find("carry on with that request?") != string::npos;
      reply.content = goesOn || words.find("\"Remove\"") != string::npos ? "Yes."
                      : words.find("\"Hm\"") != string::npos   ? "No, unless it saves."
                                                             : "No.";
    } else if (words.ends_with("REPORT_PROMPT") || words.ends_with("SHOW") ||
        (words.find("[You left this step") != string::npos &&
         words.find("REDO") == string::npos)) {
      reply.content = words;
      if (words.ends_with("HISTORY SHOW")) {
        reply.content.clear();
        for (size_t i = 0; i + 1 < user; ++i)
          if (step.messages[i].role == "user" || step.messages[i].role == "assistant")
            reply.content += step.messages[i].content + "\n";
        if (reply.content.empty())
          reply.content = "No previous turns";
      }
      if (step.chunk)
        step.chunk(reply.content);
    } else if (const auto at = words.rfind("CALL ["); at != string::npos) {
      // Skink's own notes can follow the calls.
      nlohmann::json script;
      istringstream(words.substr(at + 5)) >> script;
      size_t done = 0;
      for (size_t i = user; i < step.messages.size(); ++i)
        // The agent's own read on hand-back isn't a scripted step.
        done += step.messages[i].role == "tool" &&
                step.messages[i].tool_call_id != "look-on-return";
      if (done < script.size()) {
        auto &call = reply.tool_calls.emplace_back();
        call.id = "scripted-" + to_string(done);
        call.name = script[done].at("name");
        auto args = script[done].at("arguments");
        // REDO: in the browser tests means the same button, not the same
        // ref. Don't let a script replay an old ref without a fresh read.
        const auto &last = step.messages.back();
        if (words.find("REDO:") != string::npos &&
            words.find("[You left this step") != string::npos &&
            call.name == "pages__webpane_act" && args.at("actions").size() == 1) {
          if (last.tool_call_id != "look-on-return")
            throw runtime_error("missing fresh snapshot on hand-back");
          smatch button;
          const regex row(R"re(button "([^"]+)"[^\n]*\[ref=(e[0-9]+)\])re");
          for (sregex_iterator it(last.content.begin(), last.content.end(), row), end;
               it != end; ++it)
            if (words.find("click button " + (*it)[1].str() + ". Any words") != string::npos) {
              button = *it;
              break;
            }
          if (button.empty())
            throw runtime_error("the button to redo isn't on the returned page");
          args["actions"][0]["ref"] = button[2].str();
        }
        call.arguments = args.dump();
        if (script[done].value("together", false)) {
          const auto &next = script.at(done + 1);
          auto &queued = reply.tool_calls.emplace_back();
          queued.id = "scripted-" + to_string(done + 1);
          queued.name = next.at("name");
          queued.arguments = next.at("arguments").dump();
        }
      } else {
        if (!script.empty() && script.back().value("fail", false))
          throw runtime_error("scripted model failure after the last tool");
        // Capture the input independently of any cleanup of the answer.
        if (const char *path = getenv("SKINK_TEST_LAST_TOOL")) {
          const auto &last = step.messages.back();
          ofstream(path, ios::app) << nlohmann::json{{"name", last.tool_name},
                                                     {"text", last.content},
                                                     {"tools", step.tools.size()}}.dump()
                                   << '\n';
        }
        // TELL: what the last tool gave the model, with Skink's own notes.
        if (words.find("TELL") != string::npos)
          reply.content = step.messages.back().content;
        else
          reply.content = script.empty() ? "OK" : script.back().value("answer", "OK");
        if (step.chunk)
          step.chunk(reply.content);
        if (!script.empty() && script.back().value("truncate", false))
          throw Truncated{};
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
// Started as "codex" or a gateway's id, it passes for that one. What follows a
// slash is the account.
unique_ptr<Provider> selectProvider(const string &given, const string &root,
                                    const atomic_bool &stop) {
  const auto slash = given.find('/');
  const string source = given.substr(0, slash);
  const bool online = source == "codex" || source.starts_with("gateway-");
  // Its chats are kept where the real one's are: see Session::storeFor.
  const string folder = !online             ? root
                        : source == "codex" ? root + "/codex"
                                            : root + "/gateways/" + source.substr(8);
  auto made = make_unique<Scripted>(online ? source : "native", folder, stop);
  if (online && slash != string::npos)
    made->account = given.substr(slash + 1);
  return made;
}
