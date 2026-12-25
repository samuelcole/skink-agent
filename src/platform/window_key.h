#pragma once
#include <string>

// The app's end of WindowDoor. Built as a library of its own that Skink loads
// into its main process, because macOS judges the process that asks.

// What the agent has to be: signed for release by this team.
std::string agentOf(const std::string &team);

enum : int {
  windowNobody = -1,  // nothing answers under that name
  windowImpostor = -2, // what answers isn't Skink's agent
  windowRefused = -3, // it said no, or nothing in time
  windowUnsigned = -4, // this program isn't signed for release
};

// Asks over an xpc_connection_t that hasn't been started, and ends it. Returns
// the connection to the agent, for the caller to close, or one of the above.
int askForWindow(void *connection, const std::string &requirement);

extern "C" {
// Waits up to ten seconds, so never on the main thread. The team is this
// program's own: there's nothing to pass that would let another one answer.
__attribute__((visibility("default"))) int
skink_window_connect(const char *service);
}
