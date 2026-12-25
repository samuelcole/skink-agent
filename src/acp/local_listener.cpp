#include "acp/local_listener.h"
#include <stdexcept>
using namespace std;

#ifdef _WIN32
struct LocalListener::State {};
LocalListener::LocalListener(const string &, Handler, bool) {
  throw runtime_error("Sharing isn't available on Windows");
}
LocalListener::~LocalListener() = default;
void LocalListener::send(uint64_t, string) {}
uint64_t LocalListener::adopt(int) { return 0; }
#else
#include "platform/platform.h"
#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <uv.h>
#include <vector>

namespace {
constexpr size_t longestLine = 1024 * 1024;
// For a client that doesn't read what it's sent.
constexpr size_t mostUnsent = 16 * 1024 * 1024;

void check(bool ok, const char *what) {
  if (!ok)
    throw runtime_error(what);
}

// The directory is what keeps others out: not every system looks at the
// permissions of the socket itself.
void privateDirectory(const string &directory) {
  check(mkdir(directory.c_str(), 0700) == 0 || errno == EEXIST,
        "Cannot create the socket's directory");
  struct stat info{};
  check(lstat(directory.c_str(), &info) == 0 && S_ISDIR(info.st_mode) &&
            info.st_uid == geteuid() && (info.st_mode & 077) == 0,
        "The socket's directory isn't private");
}

// A process that was killed leaves its socket behind. Nothing else is removed.
void clearStale(const string &path, const sockaddr_un &address) {
  struct stat info{};
  if (lstat(path.c_str(), &info) != 0)
    return;
  check(S_ISSOCK(info.st_mode), "The socket's path is taken");
  const int probe = socket(AF_UNIX, SOCK_STREAM, 0);
  check(probe >= 0, "Cannot check the socket");
  const bool answers =
      connect(probe, reinterpret_cast<const sockaddr *>(&address),
              sizeof address) == 0;
  close(probe);
  check(!answers, "The socket is in use");
  unlink(path.c_str());
}

bool sameUser(uv_pipe_t &pipe) {
  uv_os_fd_t fd;
  if (uv_fileno(reinterpret_cast<uv_handle_t *>(&pipe), &fd) != 0)
    return false;
#ifdef __linux__
  ucred peer{};
  socklen_t size = sizeof peer;
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
         peer.uid == geteuid();
#else
  uid_t user;
  gid_t group;
  return getpeereid(fd, &user, &group) == 0 && user == geteuid();
#endif
}
} // namespace

// Everything here but outgoing and closing belongs to the listener's thread.
struct LocalListener::State {
  struct Client {
    uv_pipe_t pipe{};
    State *owner = nullptr;
    uint64_t number = 0;
    string unread;
    char bytes[16384];
  };
  struct Write {
    uv_write_t request{};
    string bytes;
  };

  string path;
  Handler handler;
  uv_loop_t loop{};
  uv_pipe_t server{};
  uv_async_t wake{};
  uv_signal_t ends[2]{};
  bool signals = false;
  map<uint64_t, Client *> clients;
  atomic<uint64_t> last = 0;
  thread worker;

  mutex guard;
  vector<pair<uint64_t, string>> outgoing;
  vector<pair<uint64_t, int>> adopted;
  bool closing = false;

  static uv_handle_t *handle(auto &it) {
    return reinterpret_cast<uv_handle_t *>(&it);
  }
  static uv_stream_t *stream(auto &it) {
    return reinterpret_cast<uv_stream_t *>(&it);
  }

  static void release(uv_handle_t *it) {
    delete static_cast<Client *>(it->data);
  }

  void drop(Client &client) {
    if (uv_is_closing(handle(client.pipe)))
      return;
    clients.erase(client.number);
    const auto number = client.number;
    uv_close(handle(client.pipe), release);
    handler(number, nullopt);
  }

  // Whether it has joined. One that was accepted has no connection yet.
  bool join(uint64_t number, optional<int> connection) {
    auto *client = new Client;
    client->owner = this;
    client->number = number;
    if (uv_pipe_init(&loop, &client->pipe, 0) != 0) {
      delete client;
      if (connection)
        close(*connection);
      return false;
    }
    client->pipe.data = client;
    if (connection && uv_pipe_open(&client->pipe, *connection) != 0) {
      close(*connection);
      uv_close(handle(client->pipe), release);
      return false;
    }
    if ((!connection &&
         uv_accept(stream(server), stream(client->pipe)) != 0) ||
        !sameUser(client->pipe) ||
        uv_read_start(
            stream(client->pipe),
            [](uv_handle_t *it, size_t, uv_buf_t *buffer) {
              auto &client = *static_cast<Client *>(it->data);
              *buffer = uv_buf_init(client.bytes, sizeof client.bytes);
            },
            [](uv_stream_t *it, ssize_t size, const uv_buf_t *) {
              auto &client = *static_cast<Client *>(it->data);
              client.owner->read(client, size);
            }) != 0) {
      uv_close(handle(client->pipe), release);
      return false;
    }
    clients[client->number] = client;
    return true;
  }

  void read(Client &client, ssize_t size) {
    if (size < 0)
      return drop(client);
    client.unread.append(client.bytes, static_cast<size_t>(size));
    size_t start = 0;
    for (size_t end; (end = client.unread.find('\n', start)) != string::npos;
         start = end + 1)
      handler(client.number, client.unread.substr(start, end - start));
    client.unread.erase(0, start);
    if (client.unread.size() > longestLine)
      drop(client);
  }

  void write(uint64_t number, string bytes) {
    const auto found = clients.find(number);
    if (found == clients.end())
      return;
    auto &client = *found->second;
    if (uv_stream_get_write_queue_size(stream(client.pipe)) > mostUnsent)
      return drop(client);
    auto *out = new Write;
    out->bytes = std::move(bytes);
    out->request.data = out;
    const auto buffer = uv_buf_init(out->bytes.data(),
                                    static_cast<unsigned>(out->bytes.size()));
    if (uv_write(&out->request, stream(client.pipe), &buffer, 1,
                 [](uv_write_t *it, int) {
                   delete static_cast<Write *>(it->data);
                 }) != 0) {
      delete out;
      drop(client);
    }
  }

  void woken() {
    vector<pair<uint64_t, string>> ready;
    vector<pair<uint64_t, int>> joining;
    bool ending;
    {
      lock_guard lock(guard);
      ready.swap(outgoing);
      joining.swap(adopted);
      ending = closing;
    }
    for (const auto &[number, connection] : joining)
      if (!join(number, connection))
        handler(number, nullopt);
    for (auto &[number, bytes] : ready)
      write(number, std::move(bytes));
    if (ending)
      closeAll();
  }

  void closeAll() {
    for (auto &[number, client] : clients)
      uv_close(handle(client->pipe), release);
    clients.clear();
    for (auto *it : {handle(server), handle(wake)})
      if (!uv_is_closing(it))
        uv_close(it, nullptr);
    if (signals)
      for (auto &end : ends)
        uv_close(handle(end), nullptr);
  }
};

LocalListener::LocalListener(const string &path, Handler handler, bool signals)
    : state(make_unique<State>()) {
  auto &s = *state;
  s.path = path;
  s.handler = std::move(handler);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  // libuv would cut a longer one short.
  check(path.starts_with('/') && path.size() < sizeof address.sun_path,
        "The socket's path is too long, or isn't absolute");
  memcpy(address.sun_path, path.data(), path.size());
  privateDirectory(path.substr(0, path.rfind('/')));
  clearStale(path, address);

  check(uv_loop_init(&s.loop) == 0, "Cannot start the listener");
  uv_async_init(&s.loop, &s.wake, [](uv_async_t *it) {
    static_cast<State *>(it->data)->woken();
  });
  uv_pipe_init(&s.loop, &s.server, 0);
  s.wake.data = s.server.data = &s;
  s.signals = signals;
  if (signals)
    for (auto &end : s.ends) {
      uv_signal_init(&s.loop, &end);
      end.data = &s;
    }
  try {
    if (signals)
      for (int i = 0; i < 2; ++i)
        check(uv_signal_start(&s.ends[i],
                              [](uv_signal_t *it, int) {
                                static_cast<State *>(it->data)->handler(0, nullopt);
                              },
                              i ? SIGINT : SIGTERM) == 0,
              "Cannot listen for signals");
    check(uv_pipe_bind(&s.server, path.c_str()) == 0 &&
              uv_listen(State::stream(s.server), 16,
                        [](uv_stream_t *it, int status) {
                          if (status == 0)
                            {
                            auto &s = *static_cast<State *>(it->data);
                            s.join(++s.last, nullopt);
                          }
                        }) == 0,
          "Cannot listen on the socket");
    s.worker = thread([&s] { uv_run(&s.loop, UV_RUN_DEFAULT); });
  } catch (...) {
    s.closeAll();
    uv_run(&s.loop, UV_RUN_DEFAULT);
    uv_loop_close(&s.loop);
    throw;
  }
}

LocalListener::~LocalListener() {
  auto &s = *state;
  {
    lock_guard lock(s.guard);
    s.closing = true;
  }
  uv_async_send(&s.wake);
  s.worker.join();
  uv_loop_close(&s.loop); // libuv has removed the socket
}

void LocalListener::send(uint64_t client, string line) {
  auto &s = *state;
  line += '\n';
  lock_guard lock(s.guard);
  s.outgoing.emplace_back(client, std::move(line));
  uv_async_send(&s.wake);
}

uint64_t LocalListener::adopt(int connection) {
  auto &s = *state;
  const uint64_t number = ++s.last;
  lock_guard lock(s.guard);
  s.adopted.emplace_back(number, connection);
  uv_async_send(&s.wake);
  return number;
}
#endif
