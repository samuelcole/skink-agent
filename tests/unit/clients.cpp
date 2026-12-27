// Which questions a second client may answer. The default is no.
#include "acp/clients.h"
#include <iostream>
using namespace std;
using json = nlohmann::json;

static int failures = 0;
static void expect(const string &what, bool ok) {
  if (ok)
    return;
  ++failures;
  cerr << "FAILED: " << what << "\n";
}
static json step(const json &effect, json reasons = json::array()) {
  return {{"act", "click"},
          {"agent", {{"why", "x"}, {"effect", effect}}},
          {"browser", {{"alwaysAsks", std::move(reasons)}}}};
}
static json asking(json steps, const char *kind = "actions") {
  return {{"method", "session/request_permission"},
          {"params",
           {{"toolCall",
             {{"_meta",
               {{"skink",
                 {{"ask", {{"kind", kind}, {"steps", std::move(steps)}}}}}}}}}}}};
}

int main() {
  json update = {{"sessionUpdate", "agent_message_chunk"},
                 {"content", {{"type", "text"},
                              {"text", "Skink got this error: \"Cannot save /tmp/report.pdf\""}}}};
  auto projected = Clients::forGuest({{"method", "session/update"},
                                      {"params", {{"update", update}}}});
  expect("a quoted site error stays on the Mac", projected &&
         projected->dump().find("report.pdf") == string::npos);
  const auto one = [](json it) { return asking(json::array({std::move(it)})); };
  expect("an ordinary step", Clients::ordinary(one(step("none"))));
  expect("several",
         Clients::ordinary(asking(json::array({step("none"), step("none")}))));
  for (const char *effect :
       {"pays", "publishes", "sends", "deletes", "unsure", "", "new"})
    expect(string("not one that is: ") + effect,
           !Clients::ordinary(one(step(effect))));
  for (const char *reason : {"form", "sensitive", "unchecked", "lineBreak"})
    expect(string("not one the window says asks: ") + reason,
           !Clients::ordinary(one(step("none", json::array({reason})))));
  expect("not if any step is big",
         !Clients::ordinary(asking(json::array({step("none"), step("pays")}))));

  expect("not a question without steps",
         !Clients::ordinary(asking(json::array())));
  expect("not one to do more on a site",
         !Clients::ordinary(asking(json::array({step("none")}), "level")));
  expect("not a tool that doesn't say",
         !Clients::ordinary({{"params", {{"toolCall", {{"title", "x"}}}}}}));
  for (const char *part : {"agent", "browser"}) {
    auto less = step("none");
    less.erase(part);
    expect(string("not a step without: ") + part, !Clients::ordinary(one(less)));
  }
  expect("not a step with reasons of another kind",
         !Clients::ordinary(one(step("none", nullptr))));
  expect("nothing at all", !Clients::ordinary(json()));

  // An answer carries the choice and nothing else.
  json answer = {{"id", "approval-1"},
                 {"result",
                  {{"outcome", {{"outcome", "selected"}, {"optionId", "allow"}}},
                   {"_meta", {{"skink", {{"replied", true}}}}}}}};
  expect("an answer passes", Clients::allowed(answer));
  expect("without its extras", !answer.at("result").contains("_meta") &&
                                   answer.at("result").contains("outcome"));
  return failures ? 1 : 0;
}
