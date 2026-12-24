#pragma once
#include "providers/codex/cli.h"
#include "providers/provider.h"
#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>

// Owned by one agent, and used by one thread at a time (Session::memoryAccess).
class MemoryService {
  using json = nlohmann::json;
  const std::atomic_bool *stopped; // during a call, the caller's
  Cli child;
  std::string buffer;
  int serial = 0;
  json request(std::string method, json params,
               std::chrono::milliseconds timeout, Provider *judge = nullptr);
  json sample(Provider &judge, const json &params);
  void send(json message);
  // What the local model does with a sample for this call. "memory-turn", from
  // inside a running chat turn: it's part of the chat. Otherwise it lets chats
  // go first.
  std::string session = "memory-behind";

public:
  json tools;
  MemoryService(const std::atomic_bool &stop,
                const std::filesystem::path &runtime,
                const std::filesystem::path &storage);
  // judge decides what to keep. It may live for this one message only, so it
  // is never stored. stop ends the call; the service can't be used after that.
  json call(Provider &judge, const std::atomic_bool &stop,
            const std::string &tool, json args, json meta = json::object());
  struct InTurn {
    MemoryService &service;
    explicit InTurn(MemoryService &service) : service(service) {
      service.session = "memory-turn";
    }
    ~InTurn() { service.session = "memory-behind"; }
  };
};
