#pragma once
#include "acp/local_listener.h"
#include "platform/platform.h"
#include "platform/window_door.h"
#include <chrono>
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
// Each request of theirs gets a number of our own, so that two clients can use
// the same one, and its reply goes back to whoever asked. What happens in a
// chat goes to the first client and to each one that has loaded it.
//
// Alone, as a service, nobody is on stdin. Then the window is one of those on
// the socket, one at a time, and has what the first client has here. Tasks go
// on without one, and the process ends when it's told to or its app is deleted.
class Clients {
  using json = nlohmann::json;

public:
  static constexpr std::uint64_t launcher = 0;
  struct Request {
    std::uint64_t client = launcher;
    json message;
  };

  // How the window gets in, alone. A released agent has a door for it, and no
  // other way: windowService is the door's name and team is who signed both.
  // One that nobody signed is for tests. Its window needs a secret from a file,
  // which any program of this user can read.
  // With no name at all, only this process can reach the door.
  struct Alone {
    std::optional<std::string> windowService;
    std::string team;
  };
  explicit Clients(const std::string &path,
                   const std::optional<Alone> &how = std::nullopt);
  ~Clients();
  // Waits for the next one. False once the launcher has gone or, alone, when
  // it's time to end. Alone, a window that goes says so with a message whose
  // method is "_skink/left".
  bool next(Request &request);
  // Whether anyone can be asked what only the window decides.
  bool hasWindow();
  // Whether it was told to end, by whoever started the process or the system.
  bool wasTold() const { return told; }
  void send(const json &message);
  // A connection for the window: whoever has it may be the window. Only the
  // door gives it away. -1 if there can't be one.
  int letIn();
  // The secret that a socket client has to bring in its initialize before
  // anything else it says counts. The launcher chooses it, and until then
  // nobody else gets in: any program of this user can open the socket.
  void expect(std::string key);
  // Whether the client has the chat open. The launcher has them all.
  bool follows(std::uint64_t client, const std::string &chat);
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
  // Whether this is a client that may be the window, asking to be.
  bool isWindow(std::uint64_t client, const json &message);
  void toWindow(const std::string &line);
  bool joins(std::uint64_t client, const json &message);
  void refuse(std::uint64_t client, const json &id, int code);
  void arrive(std::uint64_t client, std::optional<std::string> line);

  const bool alone;
  // For tests, see Alone. Empty when there's a door.
  std::string windowSecret;
  OwnFile own;
  bool missing = false; // it was, at the last look
  bool told = false;
  std::chrono::steady_clock::time_point nextLook;

  std::set<std::uint64_t> invited; // by the door. Under arrivals.

  // Only next()'s thread uses these.
  std::string secret;
  std::set<std::uint64_t> joined;

  std::mutex arrivals;
  std::condition_variable arrived;
  std::deque<Arrival> waiting;

  // Guards what follows, and stdout.
  std::mutex guard;
  struct Asked {
    std::uint64_t client;
    json id;
    std::string method;
    bool guest; // the window is told everything
  };
  std::map<std::string, Asked> asked;
  std::map<std::uint64_t, std::set<std::string>> following;
  std::uint64_t serial = 0;
  std::uint64_t window = 0; // alone: which one is the window, if any

  std::thread input;
  LocalListener listener; // late: its thread uses the rest
  std::optional<WindowDoor> door; // last: it uses the listener
};
