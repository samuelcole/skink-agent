// Which questions a second client may answer. The default is no.
#include "acp/clients.h"
#include <cstring>
#include <filesystem>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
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

// One connection, and what it's told.
struct Line {
  int fd;
  ~Line() { close(fd); }
  void say(const json &message) const {
    const string line = message.dump() + "\n";
    expect("it can write", write(fd, line.data(), line.size()) ==
                               static_cast<ssize_t>(line.size()));
  }
  // What it's told is said while the window's messages are taken.
  json hears(Clients &clients, const Line &window) const {
    pollfd ready{fd, POLLIN, 0};
    for (Clients::Request request; poll(&ready, 1, 20) == 0;) {
      window.say({{"jsonrpc", "2.0"}, {"id", 9}, {"method", "session/list"}});
      if (!clients.next(request))
        return {};
    }
    string line;
    for (char one; read(fd, &one, 1) == 1 && one != '\n';)
      line += one;
    return json::parse(line, nullptr, false);
  }
};
[[maybe_unused]] static json initialize(json skink = json::object()) {
  return {{"jsonrpc", "2.0"},
          {"id", 1},
          {"method", "initialize"},
          {"params", {{"_meta", {{"skink", std::move(skink)}}}}}};
}

// With a door, only the door's connections can be the window.
static void letsIn() {
  char folder[] = "/tmp/skink-clients-XXXXXX";
  expect("a folder", mkdtemp(folder) != nullptr);
  const string path = string(folder) + "/run/agent";
  const Clients::Alone signedOne{nullopt, "ABCDE12345"};
  {
    bool threw = false;
    try {
      Clients none(path, Clients::Alone{"", "ABCDE12345"});
    } catch (const runtime_error &) {
      threw = true;
    }
    expect("a signed one needs a door", threw);
  }
#ifndef __APPLE__
  {
    // Nothing here could say who the window is, so there's no such agent.
    bool threw = false;
    try {
      Clients none(path, signedOne);
    } catch (const runtime_error &) {
      threw = true;
    }
    expect("only macOS has the door", threw);
  }
#else
  {
    Clients clients(path, signedOne);
    expect("it leaves no secret", !filesystem::exists(path + ".window"));
    Clients::Request request;

    // Through the socket, whatever it says it is.
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path.data(), path.size());
    const Line other{socket(AF_UNIX, SOCK_STREAM, 0)};
    expect("it connects",
           connect(other.fd, reinterpret_cast<const sockaddr *>(&address),
                   sizeof address) == 0);
    for (const json &key : {json(""), json(nullptr), json("x")})
      other.say(initialize({{"windowKey", key}}));
    other.say(initialize());

    const Line window{clients.letIn()};
    window.say(initialize());
    expect("the first to be heard is the window",
           clients.next(request) && request.client == Clients::launcher &&
               request.message.at("method") == "initialize");
    for (int i = 0; i < 4; ++i)
      expect("the other was refused", other.hears(clients, window).contains("error"));
    expect("there is a window", clients.hasWindow());

    const Line second{clients.letIn()};
    second.say(initialize());
    window.say({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "session/new"}});
    expect("the window goes on", clients.next(request) &&
                                     request.client == Clients::launcher &&
                                     request.message.at("method") ==
                                         "session/new");
    expect("one at a time",
           second.hears(clients, window).value("/error/data/reason"_json_pointer, "") ==
               "window_open");
    shutdown(window.fd, SHUT_RDWR);
    while (clients.next(request) &&
           request.message.at("method") == "session/list")
      ;
    expect("it leaves", request.message.at("method") == "_skink/left" &&
                            !clients.hasWindow());
    second.say(initialize());
    expect("the next one", clients.next(request) &&
                               request.client == Clients::launcher &&
                               clients.hasWindow());
  }
  {
    // Nobody gave this process the name, so macOS says no.
    Clients clients(path, Clients::Alone{"io.github.samuelcole.skink-gecko."
                                         "test-door",
                                         "ABCDE12345"});
    Clients::Request request;
    expect("without its door it ends",
           !clients.next(request) && clients.wasTold());
  }
#endif
  filesystem::remove_all(folder);
}

int main() {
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
  alarm(60); // it fails, and doesn't wait for ever
  letsIn();
  return failures ? 1 : 0;
}
