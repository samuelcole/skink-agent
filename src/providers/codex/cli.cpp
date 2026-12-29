#include "cli.h"
#include "platform/platform.h"
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <thread>
#include <uv.h>
#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace std;
using namespace std::chrono_literals;
namespace {
void check(bool ok) {
  if (!ok)
    throw runtime_error("Codex transport failed");
}

string executable(const string &name) {
  size_t size = 32768;
  string path(size, '\0');
  check(uv_os_getenv("PATH", path.data(), &size) == 0);
  path.resize(size);
#ifdef _WIN32
  const auto file = name + ".exe";
  const char separator = ';';
#else
  const auto &file = name;
  const char separator = ':';
#endif
  // Never resolve the executable relative to the chat workspace.
  for (size_t start = 0; start < path.size();) {
    auto end = path.find(separator, start);
    auto candidate = nativePath(path.substr(start, end - start)) / file;
    start = end == string::npos ? path.size() : end + 1;
    error_code ec;
    if (candidate.is_absolute() && filesystem::is_regular_file(candidate, ec)) {
#ifndef _WIN32
      if (access(candidate.c_str(), X_OK) != 0) {
        continue;
      }
#endif
      auto utf8 = candidate.u8string();
      return string(utf8.begin(), utf8.end());
    }
  }
  throw runtime_error("Codex not found");
}
} // namespace

struct Cli::State {
  uv_loop_t loop{};
  uv_process_t process{};
  uv_pipe_t input{}, output{};
  uv_write_t write{};
  bool running = false, eof = false;
  // For hasExited(), and never changed once it has started: libuv's own are its
  // loop's alone.
#ifdef _WIN32
  HANDLE own = nullptr;
#else
  pid_t pid = 0;
#endif
  int status = 0, exited = -1;
  string pending, received;
  char bytes[16384];

  State() { check(uv_loop_init(&loop) == 0); }
  ~State() {
    if (running)
      uv_process_kill(&process, SIGKILL);
    uv_walk(
        &loop,
        [](uv_handle_t *handle, void *) {
          if (!uv_is_closing(handle) &&
              (handle->type != UV_PROCESS || !uv_is_active(handle)))
            uv_close(handle, nullptr);
        },
        nullptr);
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);
#ifdef _WIN32
    if (own)
      CloseHandle(own);
#endif
  }

  void pump() {
    uv_run(&loop, UV_RUN_NOWAIT);
    if (received.empty())
      this_thread::sleep_for(10ms);
  }
};

Cli::Cli(vector<string> args, const string &cwd, vector<string> environment)
    : state(make_unique<State>()) {
  auto &s = *state;
  vector<char *> env;
  if (environment.empty()) {
    args.front() = executable(args.front());
  } else {
    // Private services have a launcher-selected executable and no inherited
    // secrets.
    check(nativePath(args.front()).is_absolute());
    for (auto &entry : environment)
      env.push_back(entry.data());
    env.push_back(nullptr);
  }
  vector<char *> argv;
  for (auto &word : args)
    argv.push_back(word.data());
  argv.push_back(nullptr);
  check(uv_pipe_init(&s.loop, &s.input, 0) == 0);
  check(uv_pipe_init(&s.loop, &s.output, 0) == 0);
  uv_stdio_container_t io[3]{};
  io[0].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_READABLE_PIPE);
  io[0].data.stream = reinterpret_cast<uv_stream_t *>(&s.input);
  io[1].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
  io[1].data.stream = reinterpret_cast<uv_stream_t *>(&s.output);
  uv_process_options_t options{};
  options.env = env.empty() ? nullptr : env.data();
  options.file = argv.front();
  options.args = argv.data();
  options.cwd = cwd.c_str();
  options.stdio_count = 3;
  options.stdio = io;
  options.flags = UV_PROCESS_WINDOWS_HIDE;
  options.exit_cb = [](uv_process_t *p, int64_t code, int) {
    auto &s = *static_cast<State *>(p->data);
    s.running = false;
    s.exited = static_cast<int>(code);
    uv_close(reinterpret_cast<uv_handle_t *>(p), nullptr);
  };
  s.process.data = &s;
  check(uv_spawn(&s.loop, &s.process, &options) == 0);
  s.running = true;
#ifdef _WIN32
  check(DuplicateHandle(GetCurrentProcess(), s.process.process_handle,
                        GetCurrentProcess(), &s.own, SYNCHRONIZE, FALSE, 0));
#else
  s.pid = s.process.pid;
#endif
  s.output.data = &s;
  check(uv_read_start(
            io[1].data.stream,
            [](uv_handle_t *h, size_t, uv_buf_t *buf) {
              auto &s = *static_cast<State *>(h->data);
              *buf = uv_buf_init(s.bytes, sizeof s.bytes);
            },
            [](uv_stream_t *pipe, ssize_t n, const uv_buf_t *buf) {
              auto &s = *static_cast<State *>(pipe->data);
              if (n < 0 || s.received.size() >= 8 * 1024 * 1024) {
                s.eof = true;
                uv_read_stop(pipe);
              } else if (n)
                s.received.append(buf->base, n);
            }) == 0);
}

Cli::~Cli() = default;

void Cli::send(string message, const atomic_bool &stop) {
  auto &s = *state;
  check(message.size() <= UINT_MAX);
  s.pending = std::move(message);
  auto buf =
      uv_buf_init(s.pending.data(), static_cast<unsigned>(s.pending.size()));
  s.write.data = &s;
  check(uv_write(&s.write, reinterpret_cast<uv_stream_t *>(&s.input), &buf, 1,
                 [](uv_write_t *w, int status) {
                   auto &s = *static_cast<State *>(w->data);
                   s.status = status;
                   s.pending.clear();
                 }) == 0);
  auto deadline = chrono::steady_clock::now() + 10s;
  while (!s.pending.empty()) {
    check(!stop && chrono::steady_clock::now() < deadline);
    s.pump();
  }
  check(s.status == 0);
}

void Cli::poll(string &buffer) {
  auto &s = *state;
  s.pump();
  check(!s.eof || !s.received.empty());
  check(buffer.size() + s.received.size() <= 8 * 1024 * 1024);
  buffer.append(s.received);
  s.received.clear();
}

int Cli::exitCode() {
  // Its output closes a moment before it's gone.
  const auto deadline = chrono::steady_clock::now() + 1s;
  while (state->running && chrono::steady_clock::now() < deadline) {
    uv_run(&state->loop, UV_RUN_NOWAIT);
    this_thread::sleep_for(5ms);
  }
  return state->exited;
}

bool Cli::hasExited() const {
#ifdef _WIN32
  return WaitForSingleObject(state->own, 0) == WAIT_OBJECT_0;
#else
  // Only looks: the loop still collects it, and then there's no such child.
  siginfo_t info{};
  if (waitid(P_PID, state->pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0)
    // macOS also tells of one that's only stopped.
    return info.si_pid != 0 &&
           (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED ||
            info.si_code == CLD_DUMPED);
  return errno == ECHILD;
#endif
}
