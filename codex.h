#pragma once
#include "provider.h"
#include <atomic>
#include <chrono>
#include <sys/types.h>

class Codex final : public Provider {
  using Json = nlohmann::json;
  using Deadline = std::chrono::steady_clock::time_point;
  std::string model;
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
  explicit Codex(const std::atomic_bool &stop, const std::string &root);
  Codex(const Codex &) = delete;
  Codex &operator=(const Codex &) = delete;
  ~Codex() override;
  std::string start() override;
  common_chat_msg generate(const Generation &step) override;
};
