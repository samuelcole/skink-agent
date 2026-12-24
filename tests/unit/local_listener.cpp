// Pure plumbing test: binding, several clients at once, and that nothing
// one client sends or receives ever reaches another. No Session, no ACP,
// no store - see SKK-451 for what still has to be wired on top of this.
#include "acp/local_listener.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
using namespace std;
using namespace std::chrono_literals;

static int failures = 0;
static void expect(const string &what, bool ok) {
  if (ok)
    return;
  ++failures;
  cerr << "FAILED: " << what << "\n";
}

#ifndef _WIN32
#include <cstring>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
int connectClient(const string &path) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    close(fd);
    return -1;
  }
  strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  // LocalListener's constructor always binds and listens before it
  // returns, so by the time a test can even call this, the socket is
  // already accepting - nothing here races that.
  if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

vector<LocalListener::Event> waitForEvents(LocalListener &listener,
                                           size_t atLeast,
                                           chrono::milliseconds timeout) {
  vector<LocalListener::Event> all;
  auto deadline = chrono::steady_clock::now() + timeout;
  while (all.size() < atLeast && chrono::steady_clock::now() < deadline) {
    for (auto &event : listener.poll())
      all.push_back(std::move(event));
    if (all.size() < atLeast)
      this_thread::sleep_for(5ms);
  }
  return all;
}

bool hasLine(const vector<LocalListener::Event> &events, uint64_t client,
             const string &line) {
  for (auto &event : events)
    if (event.kind == LocalListener::Event::Kind::Line &&
        event.client == client && event.line == line)
      return true;
  return false;
}
bool hasKind(const vector<LocalListener::Event> &events, uint64_t client,
             LocalListener::Event::Kind kind) {
  for (auto &event : events)
    if (event.kind == kind && event.client == client)
      return true;
  return false;
}
string readLine(int fd, chrono::milliseconds timeout) {
  string got;
  auto deadline = chrono::steady_clock::now() + timeout;
  char byte;
  while (chrono::steady_clock::now() < deadline) {
    ssize_t n = read(fd, &byte, 1);
    if (n == 1) {
      if (byte == '\n')
        return got;
      got += byte;
    } else {
      this_thread::sleep_for(5ms);
    }
  }
  return got; // timed out; caller's expect() on the content catches it
}
} // namespace

int main() {
  auto dir = filesystem::temp_directory_path() /
             ("skink-local-listener-test-" + to_string(getpid()));
  filesystem::remove_all(dir);
  auto socketPath = (dir / "agent.sock").string();

  LocalListener listener(socketPath);

  struct stat info{};
  expect("the socket's directory exists",
         stat(dir.c_str(), &info) == 0);
  expect("the socket's directory is owner-only",
         (info.st_mode & 0777) == 0700);

  int a = connectClient(socketPath);
  expect("the first client connects", a >= 0);
  auto afterA = waitForEvents(listener, 1, 2s);
  expect("the listener sees the first client connect",
         hasKind(afterA, 1, LocalListener::Event::Kind::Connected));

  int b = connectClient(socketPath);
  expect("a second client connects at the same time", b >= 0);
  auto afterB = waitForEvents(listener, 1, 2s);
  expect("the listener sees the second client connect",
         hasKind(afterB, 2, LocalListener::Event::Kind::Connected));

  expect("writing from the first client",
         write(a, "hello-a\n", 8) == 8);
  expect("writing from the second client",
         write(b, "hello-b\n", 8) == 8);
  auto lines = waitForEvents(listener, 2, 2s);
  expect("the first client's own line arrives under its own id",
         hasLine(lines, 1, "hello-a"));
  expect("the second client's own line arrives under its own id",
         hasLine(lines, 2, "hello-b"));
  expect("the first client's line never arrives under the second id",
         !hasLine(lines, 2, "hello-a"));
  expect("the second client's line never arrives under the first id",
         !hasLine(lines, 1, "hello-b"));

  listener.send(1, "reply-a");
  listener.send(2, "reply-b");
  expect("the first client gets only its own reply",
         readLine(a, 2s) == "reply-a");
  expect("the second client gets only its own reply",
         readLine(b, 2s) == "reply-b");

  close(a);
  auto afterClose = waitForEvents(listener, 1, 2s);
  expect("the listener notices the first client leaving",
         hasKind(afterClose, 1, LocalListener::Event::Kind::Disconnected));

  // The second client is untouched by the first one leaving.
  listener.send(2, "still-here");
  expect("the second client still works after the first one disconnects",
         readLine(b, 2s) == "still-here");
  close(b);

  filesystem::remove_all(dir);
  if (failures)
    cerr << failures << " check(s) failed\n";
  return failures ? 1 : 0;
}
#else
int main() {
  // A named pipe's security on Windows is a different, still-open
  // question (see local_listener.h's class comment and SKK-451's
  // ledger): nothing here is a security boundary there yet, so there's
  // nothing meaningful to assert on this platform until that's designed.
  return 0;
}
#endif
