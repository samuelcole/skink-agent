#pragma once
#include "acp/local_listener.h"
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>

// Several clients of one agent. The first is whoever started the process, on
// stdin and stdout: it may do everything, and the process ends with it. Others
// come through a socket and may do only what allowed() lets by.
//
// Guest request IDs carry their return address internally, so two clients can
// use the same ID and only the one who asked gets the reply. What happens in a
// chat goes to the first client and to each one that has loaded it.
class Clients {
  using json = nlohmann::json;

public:
  static constexpr std::uint64_t launcher = 0;
  struct Request {
    std::uint64_t client = launcher;
    json message;
  };

  explicit Clients(const std::string &path);
  ~Clients();
  // Waits for the next one. False once the launcher has gone.
  bool next(Request &request);
  void send(const json &message);
  // The secret that a socket client has to bring in its initialize before
  // anything else it says counts. The launcher chooses it, and until then
  // nobody else gets in: any program of this user can open the socket.
  void expect(std::string key);
  // Whether the client has the chat open. The launcher has them all.
  bool follows(std::uint64_t client, const std::string &chat);
  // Supplied by the window's bridge, never used for authentication.
  const std::string &phone(std::uint64_t client) const { return joined.at(client); }
  void unfollow(std::uint64_t client, const std::string &chat);
  // Called with taskStream held, just before a replay, so that nothing that
  // happens in the chat is missed or comes twice.
  void follow(const std::string &chat);

  // While this exists, what its thread sends goes to one client only: a replay
  // is for the client that asked for it.
  class Only {
  public:
    explicit Only(std::uint64_t client);
    ~Only();
    Only(const Only &) = delete;
  };

  // Leaves in a socket client's message only what it may say. False if it may
  // not ask for this at all.
  static bool allowed(json &message);
  // Whether a socket client may answer this question. Only one about page
  // actions where every step is known to be ordinary: what pays, posts, sends
  // or deletes, or can't be told, waits for the person at the computer.
  static bool ordinary(const json &question);
  // What a socket client is told of a message that's for all who watch a task,
  // or nothing: only what it shows. The text of web pages, which tools are used
  // and with what, and where things are on this computer stay here.
  static std::optional<json> forGuest(const json &message);
  // The same for the reply to what it asked with `method`.
  static json answered(const std::string &method, const json &reply);

private:
  struct Arrival {
    std::uint64_t client;
    std::optional<std::string> line;
  };
  bool admit(Arrival &arrival, Request &request);
  bool joins(std::uint64_t client, const json &message);
  void refuse(std::uint64_t client, const json &id, int code);
  void arrive(std::uint64_t client, std::optional<std::string> line);

  // Only next()'s thread uses these.
  std::string secret;
  std::map<std::uint64_t, std::string> joined;

  std::mutex arrivals;
  std::condition_variable arrived;
  std::deque<Arrival> waiting;

  // Guards what follows, and stdout.
  std::mutex guard;
  std::map<std::uint64_t, std::set<std::string>> following;

  std::thread input;
  LocalListener listener; // last: its thread uses the rest
};
