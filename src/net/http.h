#pragma once
#include <atomic>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

using LineHandler = std::function<void(std::string)>;
// The server answered, but not with a 2xx status.
struct HttpStatus : std::runtime_error {
  long status;
  explicit HttpStatus(long status)
      : std::runtime_error("Invalid or interrupted response"), status(status) {}
};
// Stopped or failed before any of the request went out, so the server can't
// have acted on it. Anything less certain is another error.
struct NotSent : std::runtime_error {
  NotSent() : std::runtime_error("Nothing was sent") {}
};
struct HttpOptions {
  std::vector<std::string> headers;
  long timeoutSeconds = 0; // 0 keeps postJson's own limit
  // Opt in to a small, complete HTTP 400 body. Never sent to the line handler.
  std::string *badRequest = nullptr;
  // Only a complete 402 with a single matching Otari-Error-Code header.
  std::string *insufficientFunds = nullptr;
};
std::string postJson(const std::string &url, const std::string &auth,
                     const nlohmann::json &payload,
                     const std::atomic_bool *stop,
                     const LineHandler &line = {},
                     const HttpOptions &options = {});
