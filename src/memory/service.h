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
  // True for the duration of a call made from inside an already-running chat
  // turn (recallTurn/retainTurn): the model is already resident for that
  // turn, so a sample triggered from it must never wait out memory pressure.
  // Only work that arrives on its own (a direct _skink/memory or
  // providers/complete request) waits.
  bool inTurn = false;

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
    bool prior;
    explicit InTurn(MemoryService &service)
        : service(service), prior(service.inTurn) {
      service.inTurn = true;
    }
    ~InTurn() { service.inTurn = prior; }
  };
};
