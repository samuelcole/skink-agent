#pragma once
#include <functional>
#include <memory>
#include <string>

// The team that signed this program, or nothing. Only a released one has one.
std::string signingTeam();

// Where Skink's own window gets its connection to an agent that runs as a
// service. macOS checks who asks, on every message, by its signature: a socket
// can't, because a program can open one and then become another. Whoever passes
// is handed one end of a new connection. There's no secret to steal and no path
// that another program could take.
//
// macOS only. Elsewhere the constructor throws.
class WindowDoor {
  struct State;
  std::unique_ptr<State> state;

public:
  // What give returns goes to whoever asked, and is closed here. -1 is a no.
  using Give = std::function<int()>;
  // macOS won't let it listen under that name, or no longer does.
  using Lost = std::function<void()>;

  // service is a name that launchd has given this program. Without one it's a
  // door that only this process can reach, for tests.
  WindowDoor(const char *service, const std::string &requirement, Give give,
             Lost lost = [] {});
  ~WindowDoor();
  // For tests: an xpc_endpoint_t.
  void *endpoint() const;

  // What Skink's window has to be: the app's main program, which no page runs
  // in, signed for release by this team.
  static std::string windowOf(const std::string &team);
  // One program, by its identifier, that this team signed for release.
  static std::string signedBy(const std::string &team,
                              const std::string &identifier);
};
