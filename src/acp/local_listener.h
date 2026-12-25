#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

// A socket that programs of this user, on this computer, can connect to, each
// with lines of its own. It knows nothing of ACP: see clients.h.
//
// macOS and Linux only. On Windows the constructor throws, because libuv can't
// say who may open a named pipe.
class LocalListener {
  struct State;
  std::unique_ptr<State> state;

public:
  // One line from a client, or none once it has gone. Called on the listener's
  // own thread. A client's number is never 0 and never used again.
  using Handler =
      std::function<void(std::uint64_t client, std::optional<std::string>)>;

  // Creates the socket's directory for this user alone if it's missing, and
  // throws if it exists and anyone else can use it. With signals, being told to
  // end (SIGTERM or SIGINT) comes to the handler as client 0 going, and doesn't
  // end the process by itself.
  LocalListener(const std::string &path, Handler handler, bool signals = false);
  ~LocalListener();
  // From any thread. Does nothing for a client that has gone.
  void send(std::uint64_t client, std::string line);
  // Takes over a connection that's already open, as one more client, and says
  // which. From any thread.
  std::uint64_t adopt(int connection);
};
