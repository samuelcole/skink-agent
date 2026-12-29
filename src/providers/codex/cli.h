#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <vector>

// One private bidirectional stdio connection. No shell or listening socket.
class Cli {
  struct State;
  std::unique_ptr<State> state;

public:
  Cli(std::vector<std::string> args, const std::string &cwd,
      std::vector<std::string> environment = {});
  ~Cli();
  void send(std::string message, const std::atomic_bool &stop);
  void poll(std::string &buffer);
  // Once poll() has failed: how the program ended, or -1 if it hasn't.
  int exitCode();
  // Asks the system, whatever is left to read. It doesn't wait, and any thread
  // can call it.
  bool hasExited() const;
};
