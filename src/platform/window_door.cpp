#include "platform/window_door.h"
#include <stdexcept>
#ifdef __APPLE__
#include <Security/Security.h>
#include <unistd.h>
#include <xpc/xpc.h>
#endif
using namespace std;

string WindowDoor::windowOf(const string &team) {
  return signedBy(team, "io.github.samuelcole.skink-gecko");
}

string WindowDoor::signedBy(const string &team, const string &identifier) {
  // It goes into a requirement, so nothing but what a team looks like.
  if (team.size() != 10 ||
      team.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") !=
          string::npos)
    throw invalid_argument("Not a team");
  // The two fields are Apple's marks for a Developer ID certificate.
  return "anchor apple generic and identifier \"" + identifier +
         "\" and certificate leaf[subject.OU] = \"" + team +
         "\" and certificate 1[field.1.2.840.113635.100.6.2.6] exists and "
         "certificate leaf[field.1.2.840.113635.100.6.1.13] exists";
}

#ifdef __APPLE__
string signingTeam() {
  SecCodeRef self = nullptr;
  SecStaticCodeRef file = nullptr;
  CFDictionaryRef about = nullptr;
  string team;
  if (SecCodeCopySelf(kSecCSDefaultFlags, &self) == errSecSuccess &&
      SecCodeCheckValidity(self, kSecCSDefaultFlags, nullptr) == errSecSuccess &&
      SecCodeCopyStaticCode(self, kSecCSDefaultFlags, &file) == errSecSuccess &&
      SecCodeCopySigningInformation(file, kSecCSSigningInformation, &about) ==
          errSecSuccess) {
    const auto found = static_cast<CFStringRef>(
        CFDictionaryGetValue(about, kSecCodeInfoTeamIdentifier));
    char text[64];
    if (found && CFStringGetCString(found, text, sizeof text,
                                    kCFStringEncodingUTF8))
      team = text;
  }
  for (CFTypeRef one : {CFTypeRef(about), CFTypeRef(file), CFTypeRef(self)})
    if (one)
      CFRelease(one);
  return team;
}

struct WindowDoor::State {
  xpc_connection_t listener = nullptr;
  dispatch_queue_t queue = nullptr;
  Give give;
  Lost lost;

  void ask(xpc_connection_t from, xpc_object_t message) {
    // Nothing gets here that macOS hasn't checked. See the constructor.
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply)
      return; // it doesn't wait for one
    if (const int mine = give(); mine >= 0) {
      xpc_dictionary_set_fd(reply, "window", mine); // a copy
      close(mine);
    }
    xpc_connection_send_message(from, reply);
    xpc_release(reply);
  }
};

WindowDoor::WindowDoor(const char *service, const string &requirement,
                       Give give, Lost lost)
    : state(make_unique<State>()) {
  auto *s = state.get();
  s->give = std::move(give);
  s->lost = std::move(lost);
  s->queue = dispatch_queue_create("window-door", DISPATCH_QUEUE_SERIAL);
  s->listener = service ? xpc_connection_create_mach_service(
                              service, s->queue,
                              XPC_CONNECTION_MACH_SERVICE_LISTENER)
                        : xpc_connection_create(nullptr, s->queue);
  const string must = requirement;
  xpc_connection_set_event_handler(s->listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION)
      return s->lost();
    const auto from = static_cast<xpc_connection_t>(peer);
    xpc_connection_set_event_handler(from, ^(xpc_object_t message) {
      if (xpc_get_type(message) == XPC_TYPE_DICTIONARY)
        s->ask(from, message);
    });
    xpc_connection_set_target_queue(from, s->queue);
    // Every message from it is checked, and dropped if this isn't who it is.
    // If that can't be set up, nobody gets in.
    if (xpc_connection_set_peer_code_signing_requirement(from, must.c_str()))
      xpc_connection_cancel(from);
    xpc_connection_activate(from);
  });
  xpc_connection_activate(s->listener);
}

WindowDoor::~WindowDoor() {
  auto *s = state.get();
  // Whatever it was doing is done after this.
  dispatch_sync(s->queue, ^{
    s->give = [] { return -1; };
    s->lost = [] {};
  });
  xpc_connection_cancel(s->listener);
  xpc_release(s->listener);
  dispatch_release(s->queue);
  // A message that was on its way can still come, so it stays.
  state.release();
}

void *WindowDoor::endpoint() const {
  return xpc_endpoint_create(state->listener);
}
#else
string signingTeam() { return ""; }
struct WindowDoor::State {};
WindowDoor::WindowDoor(const char *, const string &, Give, Lost) {
  throw runtime_error("Only macOS can check who the window is");
}
WindowDoor::~WindowDoor() = default;
void *WindowDoor::endpoint() const { return nullptr; }
#endif
