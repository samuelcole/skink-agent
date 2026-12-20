#pragma once
#include "providers/codex/cli.h"
#include "providers/provider.h"
#include <chrono>
#include <filesystem>
#include <nlohmann/json.hpp>

// Owned by one local agent. Only the generation worker uses this connection.
class MemoryService {
  using json = nlohmann::json;
  Provider &model;
  const std::atomic_bool &stopped;
  Cli child;
  std::string buffer;
  int serial = 0;
  json request(std::string method, json params,
               std::chrono::milliseconds timeout);
  json sample(const json &params);
  void send(json message);
  // True for the duration of a call made from inside an already-running chat
  // turn (recallTurn/retainTurn): the model is already resident for that
  // turn, so a sample triggered from it must never wait out memory pressure.
  // Only work that arrives on its own (a direct _skink/memory or
  // providers/complete request) waits.
  bool inTurn = false;

public:
  json tools;
  MemoryService(Provider &provider, const std::atomic_bool &stop,
                const std::filesystem::path &runtime,
                const std::filesystem::path &storage);
  json call(const std::string &tool, json args, json meta = json::object());
  struct InTurn {
    MemoryService &service;
    bool prior;
    explicit InTurn(MemoryService &service)
        : service(service), prior(service.inTurn) {
      service.inTurn = true;
    }
    ~InTurn() { service.inTurn = prior; }
  };
};
