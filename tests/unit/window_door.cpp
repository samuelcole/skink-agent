// Who gets a connection as Skink's window. macOS does the checking, so this is
// about whether it's asked the right thing: a program that isn't Skink's window
// gets nothing. That the real one gets in takes a signed app.
#include "platform/window_door.h"
#include "platform/window_key.h"
#include <atomic>
#include <ctime>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <xpc/xpc.h>
using namespace std;

static int failures = 0;
static void expect(const string &what, bool ok) {
  if (ok)
    return;
  ++failures;
  cerr << "FAILED: " << what << "\n";
}

struct Asked {
  bool in = false, refused = false;
  string heard;
};

// Asks as this program, which is signed by nobody. mine is what it asks of the
// other side.
static Asked ask(const string &requirement, atomic<int> &given,
                 const char *mine = nullptr) {
  WindowDoor door(nullptr, requirement, [&] {
    ++given;
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
      return -1;
    (void)!write(ends[0], "hello", 5);
    close(ends[0]);
    return ends[1];
  });
  const auto endpoint = static_cast<xpc_endpoint_t>(door.endpoint());
  xpc_connection_t to = xpc_connection_create_from_endpoint(endpoint);
  xpc_connection_set_event_handler(to, ^(xpc_object_t){});
  Asked result;
  if (mine && xpc_connection_set_peer_code_signing_requirement(to, mine))
    cerr << "a bad requirement\n";
  xpc_connection_activate(to);
  // One that's dropped has no answer, so don't wait for ever.
  auto *answer = &result;
  const auto done = dispatch_semaphore_create(0);
  const auto queue = dispatch_queue_create("asks", nullptr);
  xpc_object_t message = xpc_dictionary_create(nullptr, nullptr, 0);
  xpc_connection_send_message_with_reply(to, message, queue, ^(xpc_object_t reply) {
    if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
      if (const int fd = xpc_dictionary_dup_fd(reply, "window"); fd >= 0) {
        answer->in = true;
        char bytes[16];
        const auto size = read(fd, bytes, sizeof bytes);
        answer->heard.assign(bytes, size > 0 ? size : 0);
        close(fd);
      }
    } else
      answer->refused = true;
    dispatch_semaphore_signal(done);
  });
  xpc_release(message);
  if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0) {
    xpc_connection_cancel(to); // it answers now, with an error
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
  }
  xpc_connection_cancel(to);
  return result;
}

int main() {
  const string me = "identifier \"window-door-test\"";
  atomic<int> given = 0;
  auto it = ask(me, given);
  expect("whoever it's for gets a working connection",
         it.in && it.heard == "hello" && given == 1);

  given = 0;
  for (const auto &[name, requirement] :
       {pair<string, string>{"Skink's window", WindowDoor::windowOf("ABCDE12345")},
        {"another program", "identifier \"io.github.samuelcole.skink-gecko\""},
        {"anyone with a certificate", "anchor apple generic"},
        {"a requirement that isn't one", "identifier"},
        {"none at all", ""}}) {
    it = ask(requirement, given);
    expect("nobody else gets in: " + name, !it.in && given == 0);
  }
  // The window asks the same of the agent, and gets nothing from another.
  it = ask(me, given, "anchor apple generic and identifier \"skink-agent\"");
  expect("nothing from a program that took the agent's name", !it.in);

  // The app's end, on the same terms.
  const auto key = [&](const string &theirs, const string &mine) {
    WindowDoor door(nullptr, theirs, [&] {
      ++given;
      int ends[2];
      if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
        return -1;
      close(ends[0]);
      return ends[1];
    });
    const auto to = xpc_connection_create_from_endpoint(
        static_cast<xpc_endpoint_t>(door.endpoint()));
    const int result = askForWindow(to, mine);
    xpc_release(to);
    return result;
  };
  given = 0;
  const int fd = key(me, me);
  expect("the app gets a connection", fd >= 0 && given == 1);
  expect("that nothing it starts can have",
         fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
  if (fd >= 0)
    close(fd);
  expect("it takes nothing from a program that isn't the agent",
         key(me, agentOf("ABCDE12345")) == windowImpostor);
  expect("nor if it can't check", key(me, "identifier") == windowImpostor);
  given = 0;
  const auto began = time(nullptr);
  expect("the agent gives it nothing",
         key(WindowDoor::windowOf("ABCDE12345"), me) < 0 && given == 0);
  expect("and it doesn't wait for ever", time(nullptr) - began < 15);
  expect("a program nobody signed doesn't ask",
         skink_window_connect("io.github.samuelcole.skink-gecko.nobody") ==
             windowUnsigned);
  expect("this one is signed by nobody", signingTeam().empty());
  for (const char *bad : {"", "ABCDE1234", "ABCDE123456", "abcde12345",
                          "A\" or true", "ABCDE1234\""}) {
    bool threw = false;
    try {
      WindowDoor::windowOf(bad);
    } catch (const invalid_argument &) {
      threw = true;
    }
    expect(string("not a team: ") + bad, threw);
  }
  return failures ? 1 : 0;
}
