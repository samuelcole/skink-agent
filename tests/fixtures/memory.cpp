// Script generation only. Use the production session, store, MCP and ACP code.
// A user message ending in "CALL [{"name":…,"arguments":{…}},…]" makes exactly
// those calls, one model step each. One ending in "SHOW" or "REPORT_PROMPT"
// gets back the whole user message the model was sent, hint() and recalled
// text included, and so does one about a step that was left to the person,
// unless it says REDO: then the calls are made again. With TELL in it, a CALL
// message ends with the last tool's result. A yes-or-no question about a button
// gets "No.", or something else for one called Remove, Hm or Broken. For one
// of the four names a list can repeat (Open, View, Download, Play), it says
// "No." unless a word of the row quoted after "in a row that reads" also
// turns up in what the user said: a stand-in for a real model reading the two
// together, never a list of what those words mean. One about a
// message that holds "FROM BEFORE" gets "yes". A request
// with "WAIT FOR STOP" anywhere in the user message, also in a question about
// it, gets no answer until it's ended: by Stop, or by that question's own time
// limit. Asked by the memory service whether to keep a message, it says yes, as
// typed, and that each word starting with "secret-" is a password. Any other
// message opens a page twice.
#include "providers/provider.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>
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
    // See wantsNext(). "MOVE ON" in the message means the next one, and
    // "UNCLEAR" gets no answer.
    if (words.ends_with("Answer with the number only.")) {
      reply.content = words.find("MOVE ON") != string::npos ? "3"
                      : words.find("UNCLEAR") != string::npos ? "" : "1";
      return reply;
    }
    if (words.ends_with("yes or no.")) { // see yesOrNo(): asked about one button
      if (words.find("\"Broken\"") != string::npos)
        throw runtime_error("no answer");
      if (words.find("rather than a question?") != string::npos) {
        reply.content = words.find("PLEASE DO") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("say that this was done?") != string::npos) {
        reply.content = words.find("answered: \"OK\"") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("being read aloud now?") != string::npos) {
        reply.content = words.find("now playing") != string::npos ? "Yes." : "No.";
        return reply;
      }
      if (words.find("a step in doing what the user wants?") != string::npos) {
        static const vector<string> ambiguous = {"\"Open\"", "\"View\"", "\"Download\"", "\"Play\""};
        const bool couldBeAnything = words.find("\"Something else\"") == string::npos &&
            any_of(ambiguous.begin(), ambiguous.end(), [&](const string &name) {
              return words.find("called " + name) != string::npos;
            });
        if (!couldBeAnything) {
          reply.content = words.find("\"Something else\"") != string::npos ? "No." : "Yes.";
          return reply;
        }
        // Only the row named with it, not the name alone, says which one it is.
        const string marker = ", in a row that reads \"";
        const auto at = words.find(marker);
        string row = at == string::npos ? "" : words.substr(at + marker.size(),
            words.find('"', at + marker.size()) - at - marker.size());
        const string saidMarker = "The user said: \"";
        const auto saidAt = words.find(saidMarker);
        const string said = saidAt == string::npos ? "" : words.substr(saidAt + saidMarker.size(),
            words.find("\"\nThe page", saidAt) - saidAt - saidMarker.size());
        bool overlap = false;
        istringstream rowWords(row);
        for (string word; rowWords >> word && !overlap;) {
          while (!word.empty() && !isalnum(static_cast<unsigned char>(word.back())))
            word.pop_back();
          overlap = word.size() >= 4 && said.find(word) != string::npos;
        }
        reply.content = overlap ? "Yes." : "No.";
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
