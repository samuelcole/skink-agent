#include "acp/local_listener.h"
#include "platform/platform.h"
#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <uv.h>
using namespace std;

namespace {
void check(bool ok, const char *what) {
  if (!ok)
    throw runtime_error(what);
}
} // namespace

struct LocalListener::State {
  uv_loop_t loop{};
  uv_pipe_t server{};
  string path;

  struct Client {
    uv_pipe_t pipe{};
    State *owner = nullptr;
    uint64_t id = 0;
    char bytes[16384];
    string incoming;
    bool closed = false; // the close callback has run; safe to free now
  };
  vector<unique_ptr<Client>> clients;
  uint64_t nextId = 1;
  vector<LocalListener::Event> queued;

  State() { check(uv_loop_init(&loop) == 0, "Cannot start local listener loop"); }
  ~State() {
    uv_walk(
        &loop,
        [](uv_handle_t *handle, void *) {
          if (!uv_is_closing(handle))
            uv_close(handle, nullptr);
        },
        nullptr);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
#ifndef _WIN32
    // Best effort: if the process is killed outright instead of exiting
    // cleanly, the next listener's own constructor clears the stale file.
    error_code ignored;
    filesystem::remove(path, ignored);
#endif
  }
};

namespace {
void onRead(uv_stream_t *stream, ssize_t n, const uv_buf_t *) {
  auto &client = *static_cast<LocalListener::State::Client *>(stream->data);
  auto &s = *client.owner;
  if (n < 0) {
    uv_close(reinterpret_cast<uv_handle_t *>(&client.pipe),
              [](uv_handle_t *handle) {
                static_cast<LocalListener::State::Client *>(handle->data)
                    ->closed = true;
              });
    s.queued.push_back({LocalListener::Event::Kind::Disconnected, client.id, {}});
    return;
  }
  if (n == 0)
    return; // nothing actually read this time
  client.incoming.append(client.bytes, static_cast<size_t>(n));
  // A client that never sends a newline can't grow this without bound.
  if (client.incoming.size() > (1u << 20)) {
    uv_close(reinterpret_cast<uv_handle_t *>(&client.pipe),
              [](uv_handle_t *handle) {
                static_cast<LocalListener::State::Client *>(handle->data)
                    ->closed = true;
              });
    s.queued.push_back({LocalListener::Event::Kind::Disconnected, client.id, {}});
    return;
  }
  size_t pos;
  while ((pos = client.incoming.find('\n')) != string::npos) {
    s.queued.push_back(
        {LocalListener::Event::Kind::Line, client.id, client.incoming.substr(0, pos)});
    client.incoming.erase(0, pos + 1);
  }
}
void onAlloc(uv_handle_t *handle, size_t, uv_buf_t *buf) {
  auto &client = *static_cast<LocalListener::State::Client *>(handle->data);
  *buf = uv_buf_init(client.bytes, sizeof client.bytes);
}
void onConnection(uv_stream_t *server, int status) {
  auto &s = *static_cast<LocalListener::State *>(server->data);
  if (status != 0)
    return; // a failed accept is simply never offered as a connection
  auto client = make_unique<LocalListener::State::Client>();
  client->owner = &s;
  client->id = s.nextId++;
  if (uv_pipe_init(&s.loop, &client->pipe, 0) != 0)
    return;
  client->pipe.data = client.get();
  if (uv_accept(server, reinterpret_cast<uv_stream_t *>(&client->pipe)) != 0) {
    uv_close(reinterpret_cast<uv_handle_t *>(&client->pipe), nullptr);
    return;
  }
  s.queued.push_back({LocalListener::Event::Kind::Connected, client->id, {}});
  uv_read_start(reinterpret_cast<uv_stream_t *>(&client->pipe), onAlloc, onRead);
  s.clients.push_back(std::move(client));
}
} // namespace

LocalListener::LocalListener(const string &path) : state(make_unique<State>()) {
  auto &s = *state;
  s.path = path;
#ifndef _WIN32
  filesystem::path native = nativePath(path);
  filesystem::create_directories(native.parent_path());
  // Belt and suspenders: initializePlatform's process-wide umask(0077)
  // already keeps a freshly created socket file owner-only, but this is
  // the one path callers rely on as an actual security boundary (see the
  // header), so it's set explicitly here too rather than only implied by
  // the process's own umask.
  error_code ignored;
  filesystem::permissions(native.parent_path(), filesystem::perms::owner_all,
                         filesystem::perm_options::replace, ignored);
  filesystem::remove(native, ignored);
#endif
  check(uv_pipe_init(&s.loop, &s.server, 0) == 0, "Cannot create local listener");
  check(uv_pipe_bind(&s.server, path.c_str()) == 0, "Cannot bind local listener");
  s.server.data = &s;
  check(uv_listen(reinterpret_cast<uv_stream_t *>(&s.server), 16, onConnection) == 0,
        "Cannot listen on local endpoint");
}

LocalListener::~LocalListener() = default;

vector<LocalListener::Event> LocalListener::poll() {
  auto &s = *state;
  uv_run(&s.loop, UV_RUN_NOWAIT);
  auto out = std::move(s.queued);
  s.queued.clear();
  s.clients.erase(remove_if(s.clients.begin(), s.clients.end(),
                            [](auto &c) { return c->closed; }),
                  s.clients.end());
  return out;
}

void LocalListener::send(uint64_t client, const string &line) {
  auto &s = *state;
  auto it = find_if(s.clients.begin(), s.clients.end(),
                    [&](auto &c) { return c->id == client && !c->closed; });
  if (it == s.clients.end())
    return;
  // Freed by the write callback below, once libuv is done with the bytes.
  auto *payload = new string(line + "\n");
  auto *req = new uv_write_t;
  req->data = payload;
  uv_buf_t buf = uv_buf_init(payload->data(), static_cast<unsigned>(payload->size()));
  int ok = uv_write(req, reinterpret_cast<uv_stream_t *>(&(*it)->pipe), &buf, 1,
                    [](uv_write_t *req, int) {
                      delete static_cast<string *>(req->data);
                      delete req;
                    });
  if (ok != 0) {
    delete payload;
    delete req;
  }
}
