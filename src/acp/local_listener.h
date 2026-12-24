#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// One local endpoint that any number of clients on this computer - never
// another machine - can connect to at once, each over its own private byte
// stream, so one running agent can eventually be shared by several windows
// (or, later, a local test page) instead of each spawning its own process
// and taking the store's exclusive lock (see platform.h's lockStore).
//
// This is plumbing only: lines in, lines out, per connected client. It
// carries no ACP, JSON-RPC, or session meaning at all - Session::serve
// still owns every bit of that, unchanged, today over stdio. Wiring a
// LocalListener into Session's own dispatch, so more than one client can
// actually share one running turn, is its own later, deep-review change.
//
// On POSIX this binds a Unix-domain socket inside its own directory,
// created owner-only (see initializePlatform's process-wide umask, applied
// again explicitly here since this path is the thing callers rely on for
// "only this user can open it" - never a bare TCP port, which any program
// on the machine could otherwise reach.
//
// Windows note: a named pipe doesn't carry filesystem permissions the way
// a Unix-domain socket's containing directory does. This class binds one
// there today (uv_pipe_bind accepts the same kind of path), but nothing in
// it yet restricts which other processes on the machine may open that
// pipe - unlike the POSIX side, this is not yet a security boundary on
// Windows. See SKK-451's ledger; needs its own design (most likely a
// custom security descriptor, the way saveStore's own Windows branch
// already builds one) before this ships there.
class LocalListener {
  struct State;
  std::unique_ptr<State> state;

public:
  // path identifies the endpoint: a filesystem path on POSIX (inside a
  // directory this creates with owner-only permissions), a pipe name on
  // Windows (see the class comment above). A stale socket file left by a
  // process that didn't exit cleanly is cleared first - safe only because
  // a caller must already hold that store's exclusive lock (lockStore)
  // before constructing this, so nothing else can still be listening
  // there. Throws if the endpoint can't be bound.
  explicit LocalListener(const std::string &path);
  ~LocalListener();

  struct Event {
    enum class Kind { Connected, Line, Disconnected } kind;
    std::uint64_t client; // unique for this listener's whole lifetime
    std::string line;     // only for Kind::Line: one message, no "\n"
  };

  // Advances the listener and returns what happened since the last call,
  // in the order it happened. Never blocks - a caller that wants to wait
  // polls on its own schedule, the same way providers/codex's Cli::poll
  // already does for its one subprocess connection.
  std::vector<Event> poll();

  // Sends one line to a still-connected client. Does nothing, silently,
  // for a client that has already disconnected: that's a race between
  // this call and the client going away, not a caller error, and the
  // matching Disconnected event is already queued or already delivered.
  void send(std::uint64_t client, const std::string &line);
};
