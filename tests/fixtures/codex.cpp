#include <cstdlib>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#ifndef _WIN32
#include <fcntl.h>
#endif

using namespace std;
using json = nlohmann::json;

int main(int argc, char **argv) {
  if (argc < 3 || string(argv[1]) != "app-server" ||
      string(argv[2]) != "--stdio")
    return 2;
#ifndef _WIN32
  if (auto fd = getenv("SENTINEL_FD"); fd && fcntl(atoi(fd), F_GETFD) != -1)
    return 3;
#endif
  for (string line; getline(cin, line);) {
    auto req = json::parse(line);
    if (!req.contains("id"))
      continue;
    string method = req.at("method");
    ofstream("calls", ios::app) << method << endl;
    json result = json::object();
    if (method == "account/read")
      result["account"]["type"] = string(getenv("ACCOUNT"));
    else if (method == "config/read")
      result["config"] = json::parse(getenv("CONFIG"));
    else if (method == "model/list")
      result["data"] = json::array({{{"model", "test"}, {"isDefault", true}}});
    else if (method == "thread/start")
      result["thread"]["id"] = "thread";
    else if (method == "turn/start")
      result["turn"]["id"] = "turn";
    cout << json{{"id", req.at("id")}, {"result", result}} << endl;
    if (method != "turn/start")
      continue;
    auto input = req.at("params").at("input").at(0).at("text").get<string>();
    auto transcript = json::parse(input);
    ofstream("inputs", ios::app) << transcript.dump() << endl;
    // Match only the newest message, never a past turn still carried in the
    // transcript (e.g. a recorded cancellation note from an earlier turn).
    auto latest = transcript.at("messages").back().at("content").get<string>();
    auto delta = [](string text) {
      cout << json{{"method", "item/agentMessage/delta"},
                   {"params",
                    {{"threadId", "thread"},
                     {"turnId", "turn"},
                     {"delta", text}}}}
           << endl;
    };
    // Words and a call in one reply, once or, asked for "every time", always.
    static bool always = false;
    always = always || latest.find("Both every time") != string::npos;
    if (always || latest.find("Both") != string::npos) {
      delta(json{{"action", "pages__webpane_read"},
                 {"arguments", "{}"},
                 {"text", "Let me read it."}}
                .dump());
      cout << json{{"method", "turn/completed"},
                   {"params",
                    {{"threadId", "thread"},
                     {"turn", {{"id", "turn"}, {"status", "completed"}}}}}}
           << endl;
      continue;
    }
    delta(R"({"action":"","arguments":"","text":"mari)");
    // Deliberately leave a turn pending until the client cancels it.
    if (latest.find("Count from") != string::npos)
      continue;
    delta(R"(gold"})");
    cout << json{{"method", "turn/completed"},
                 {"params",
                  {{"threadId", "thread"},
                   {"turn", {{"id", "turn"}, {"status", "completed"}}}}}}
         << endl;
  }
}
