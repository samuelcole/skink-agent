#include "inference.h"
#include <chrono>
#include <csignal>
#include <curl/curl.h>
#include <filesystem>
#include <iostream>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

int llama_server(int argc, char **argv);
extern char **environ;
using namespace std::chrono_literals;

int run_model(char **argv) {
  // Exit even if the ACP parent was forcibly terminated.
  auto parent = getppid();
  std::thread([parent] {
    while (parent > 1 && getppid() == parent)
      std::this_thread::sleep_for(500ms);
    _exit(0);
  }).detach();
  std::vector<std::string> args = {"skink-agent", "--host",
                                   argv[3],       "--no-ui",
                                   "--offline",   "-m",
                                   argv[2],       "-a",
                                   "local",       "-np",
                                   "1",           "-c",
                                   "32768",       "--reasoning",
                                   "off",         "--reasoning-budget",
                                   "0",           "--temp",
                                   "0",           "--seed",
                                   "42",          "--no-context-shift"};
  std::vector<char *> words;
  for (auto &s : args)
    words.push_back(s.data());
  words.push_back(nullptr);
  return llama_server(args.size(), words.data());
}

static size_t discard(char *, size_t size, size_t count, void *) {
  return size * count;
}

void Inference::start(const char *binary, const char *model) {
  if (!std::filesystem::is_regular_file(model))
    throw std::runtime_error("Select a local GGUF model");
  char pattern[] = "/tmp/skink-agent.XXXXXXXX";
  if (!mkdtemp(pattern))
    throw std::runtime_error("Cannot create private inference directory");
  directory = pattern;
  socket = directory + "/model.sock";
  char mode[] = "--model-worker";
  char *args[] = {const_cast<char *>(binary), mode, const_cast<char *>(model),
                  socket.data(), nullptr};
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addclose(&files, STDIN_FILENO);
  posix_spawn_file_actions_adddup2(&files, STDERR_FILENO, STDOUT_FILENO);
  int err = posix_spawnp(&pid, binary, &files, nullptr, args, environ);
  posix_spawn_file_actions_destroy(&files);
  if (err) {
    pid = -1;
    throw std::runtime_error("Cannot launch model worker");
  }
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                           curl_easy_cleanup);
  auto h = curl.get();
  if (!h ||
      curl_easy_setopt(h, CURLOPT_UNIX_SOCKET_PATH, socket.c_str()) != CURLE_OK)
    throw std::runtime_error("Private sockets unavailable");
  curl_easy_setopt(h, CURLOPT_URL, "http://localhost/health");
  curl_easy_setopt(h, CURLOPT_PROXY, "");
  curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, 500L);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, discard);
  auto deadline = std::chrono::steady_clock::now() + 90s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (waitpid(pid, nullptr, WNOHANG) == pid) {
      pid = -1;
      throw std::runtime_error("Local model failed to load");
    }
    if (curl_easy_perform(h) == CURLE_OK) {
      long status = 0;
      curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
      if (status == 200)
        return;
    }
    std::this_thread::sleep_for(100ms);
  }
  throw std::runtime_error("Local model startup timed out");
}

Inference::~Inference() {
  if (pid > 0) {
    kill(pid, SIGTERM);
    for (int i = 0; i < 30; ++i) {
      if (waitpid(pid, nullptr, WNOHANG) == pid) {
        pid = -1;
        break;
      }
      std::this_thread::sleep_for(100ms);
    }
    if (pid > 0) {
      kill(pid, SIGKILL);
      waitpid(pid, nullptr, 0);
    }
  }
  if (!directory.empty()) {
    unlink(socket.c_str());
    rmdir(directory.c_str());
  }
}
