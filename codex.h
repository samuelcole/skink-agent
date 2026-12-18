#pragma once
#include "agent.h"
#include <atomic>
#include <chrono>
#include <sys/types.h>

class Codex {
  using Json = nlohmann::json;
  using Deadline = std::chrono::steady_clock::time_point;
  const std::atomic_bool &stopped;
  std::string directory, buffer, threadId, session;
  Json expected, catalog;
  int channel = -1;
  pid_t pid = -1;
  int serial = 0;

  void closeServer();
  void sendMessage(const Json &msg);
  Json receive(Deadline deadline);
  Json call(const std::string &method, Json params);
  void connectServer();

public:
  std::string model;
  explicit Codex(const std::atomic_bool &stop, std::string cwd);
  Codex(const Codex &) = delete;
  Codex &operator=(const Codex &) = delete;
  ~Codex();
  common_chat_msg generate(const std::string &sid, const Json &messages,
                           const Json &tools,
                           const agent_cpp::ResponseCallback &chunk);
};
