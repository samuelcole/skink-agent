#include "platform/window_key.h"
#include "platform/window_door.h"
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <xpc/xpc.h>
using namespace std;

string agentOf(const string &team) {
  return WindowDoor::signedBy(team, "skink-agent");
}

int askForWindow(void *connection, const string &requirement) {
  // Shared with the answer, which can come after the wait is over.
  struct Answer {
    mutex guard;
    int result = windowRefused;
    bool late = false;
    dispatch_semaphore_t come = dispatch_semaphore_create(0);
    ~Answer() { dispatch_release(come); }
  };
  const auto to = static_cast<xpc_connection_t>(connection);
  const auto answer = make_shared<Answer>();
  xpc_connection_set_event_handler(to, ^(xpc_object_t){});
  const bool checked =
      xpc_connection_set_peer_code_signing_requirement(
          to, requirement.c_str()) == 0;
  if (!checked) {
    // Without the check, nothing it says counts.
    xpc_connection_cancel(to);
    xpc_connection_activate(to);
    return windowImpostor;
  }
  xpc_connection_activate(to);
  const auto queue = dispatch_queue_create("skink-window", nullptr);
  const auto message = xpc_dictionary_create(nullptr, nullptr, 0);
  xpc_connection_send_message_with_reply(
      to, message, queue, ^(xpc_object_t reply) {
        int result = windowNobody;
        if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
          result = xpc_dictionary_dup_fd(reply, "window");
          if (result < 0)
            result = windowRefused;
          else
            // Pages' processes start from here, and must not have it.
            fcntl(result, F_SETFD, FD_CLOEXEC);
        } else if (reply == XPC_ERROR_PEER_CODE_SIGNING_REQUIREMENT)
          result = windowImpostor;
        {
          lock_guard lock(answer->guard);
          if (!answer->late)
            answer->result = result;
          else if (result >= 0)
            close(result);
        }
        dispatch_semaphore_signal(answer->come);
      });
  xpc_release(message);
  dispatch_semaphore_wait(answer->come,
                          dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
  int result;
  {
    lock_guard lock(answer->guard);
    answer->late = true;
    result = answer->result;
  }
  xpc_connection_cancel(to);
  dispatch_release(queue);
  return result;
}

int skink_window_connect(const char *service) {
  try {
    const auto team = signingTeam();
    if (team.empty())
      return windowUnsigned;
    const auto to = xpc_connection_create_mach_service(service, nullptr, 0);
    const int result = askForWindow(to, agentOf(team));
    xpc_release(to);
    return result;
  } catch (...) {
    return windowRefused; // the caller isn't C++
  }
}
