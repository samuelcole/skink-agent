// The socket itself: who can reach it, and that clients' lines never cross.
// What clients may say over it is tests/integration/sharing.py's.
#include "acp/local_listener.h"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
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

struct Heard {
  mutex guard;
  condition_variable changed;
  vector<pair<uint64_t, optional<string>>> all;
  LocalListener::Handler handler() {
    return [this](uint64_t client, optional<string> line) {
      lock_guard lock(guard);
      all.emplace_back(client, std::move(line));
      changed.notify_all();
    };
  }
  bool has(uint64_t client, const optional<string> &line) {
    unique_lock lock(guard);
    return changed.wait_for(lock, 5s, [&] {
      return find(all.begin(), all.end(), pair(client, line)) != all.end();
    });
  }
  size_t count() {
    lock_guard lock(guard);
    return all.size();
  }
};

static int reach(const string &path) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  strncpy(address.sun_path, path.c_str(), sizeof address.sun_path - 1);
  const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0)
    return fd;
  close(fd);
  return -1;
}
static void say(int fd, const string &words) {
  for (size_t at = 0; at < words.size();) {
    const auto size = write(fd, words.data() + at, words.size() - at);
    if (size <= 0)
      return;
    at += size;
  }
}
// The next line, or "" at the end or after five seconds.
static string hear(int fd) {
  string line;
  for (char c;;) {
    pollfd ready{fd, POLLIN, 0};
    if (poll(&ready, 1, 5000) != 1 || read(fd, &c, 1) != 1 || c == '\n')
      return line;
    line += c;
  }
}
static bool refuses(const string &path) {
  try {
    LocalListener listener(path, [](uint64_t, optional<string>) {});
    return false;
  } catch (const runtime_error &) {
    return true;
  }
}

int main() {
  signal(SIGPIPE, SIG_IGN);
  char base[] = "/tmp/skink-listener-XXXXXX";
  const string root = mkdtemp(base), folder = root + "/run",
               path = folder + "/agent";
  {
    Heard heard;
    LocalListener listener(path, heard.handler());
    struct stat info{};
    expect("its directory is this user's alone",
           stat(folder.c_str(), &info) == 0 && (info.st_mode & 0777) == 0700);

    const int a = reach(path);
    say(a, "from a\nand ");
    expect("a line arrives", heard.has(1, "from a"));
    const int b = reach(path);
    say(b, "from b\n");
    say(a, "more\n");
    expect("a second client's too", heard.has(2, "from b"));
    expect("a line in two pieces is one", heard.has(1, "and more"));
    listener.send(2, "to b");
    listener.send(1, "to a");
    expect("each hears its own", hear(a) == "to a" && hear(b) == "to b");

    close(a);
    expect("one leaves", heard.has(1, nullopt));
    listener.send(1, "to no one");
    listener.send(2, "still here");
    expect("the other stays", hear(b) == "still here");

    const int c = reach(path);
    say(c, string(2 * 1024 * 1024, 'x'));
    expect("a line without end is cut off", heard.has(3, nullopt));
    close(c);
    listener.send(2, string(3 * 1024 * 1024, 'y'));
    expect("a long one is whole on the way out",
           hear(b).size() == 3 * 1024 * 1024);
    expect("nothing else was heard", heard.count() == 5);

    // One that never reads doesn't make the agent hold everything for it.
    const int d = reach(path);
    say(d, "hello\n");
    expect("a fourth", heard.has(4, "hello"));
    for (int i = 0; i < 40; ++i)
      listener.send(4, string(1024 * 1024, 'z'));
    expect("one that never reads is let go", heard.has(4, nullopt));
    close(d);
    close(b);
    // It looks by connecting, so it counts as a client.
    expect("a second listener is refused", refuses(path));
  }
  expect("the socket goes with it", !filesystem::exists(path));

  // What a killed process leaves behind.
  const int left = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  strncpy(address.sun_path, path.c_str(), sizeof address.sun_path - 1);
  expect("a socket is left",
         ::bind(left, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
  close(left);
  expect("a dead socket is replaced", !refuses(path));

  if (FILE *file = fopen(path.c_str(), "w"))
    fclose(file);
  expect("a file is not", refuses(path) && filesystem::exists(path));
  filesystem::remove(path);
  chmod(folder.c_str(), 0750);
  expect("a directory others can enter is refused", refuses(path));
  chmod(folder.c_str(), 0700);
  filesystem::create_directory_symlink(folder, root + "/link");
  expect("a link to one is refused", refuses(root + "/link/agent"));
  expect("a path too long is refused, not cut",
         refuses(folder + "/" + string(120, 'a')));
  expect("a relative path is refused", refuses("agent"));
  filesystem::remove_all(root);
  return failures ? 1 : 0;
}
