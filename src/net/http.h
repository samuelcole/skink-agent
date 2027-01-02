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
  bool otariCode; // a single recognized header matching this status
  long retryAfter; // seconds, or 0 if the server didn't say
  explicit HttpStatus(long status, bool otariCode = false, long retryAfter = 0)
      : std::runtime_error("Invalid or interrupted response"), status(status),
        otariCode(otariCode), retryAfter(retryAfter) {}
};
// Stopped or failed before any of the request went out, so the server can't
// have acted on it. Anything less certain is another error.
struct NotSent : std::runtime_error {
  NotSent() : std::runtime_error("Nothing was sent") {}
};
// Only requested by a caller that has verified the destination is Otari.
struct OtariResponse {
  enum class Hosted { unknown, no, yes };
  std::string provider;
  Hosted hosted = Hosted::unknown;
  bool singleAttempt = false;
};
struct HttpOptions {
  std::vector<std::string> headers;
  long timeoutSeconds = 0; // 0 keeps postJson's own limit
  // Small, complete 400 or Otari credit 402 body, never sent to the line handler.
  std::string *refusal = nullptr;
  // Ends the request like stop: the account it's for was left.
  const std::atomic_bool *left = nullptr;
  OtariResponse *otari = nullptr;
};
std::string postJson(const std::string &url, const std::string &auth,
                     const nlohmann::json &payload,
                     const std::atomic_bool *stop,
                     const LineHandler &line = {},
                     const HttpOptions &options = {});
