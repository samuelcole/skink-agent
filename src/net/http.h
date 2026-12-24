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
struct HttpOptions {
  std::vector<std::string> headers;
  long timeoutSeconds = 0; // 0 keeps postJson's own limit
};
// `body` is JSON already, for when the order of its fields matters.
std::string postBody(const std::string &url, const std::string &auth,
                     const std::string &body, const std::atomic_bool *stop,
                     const LineHandler &line = {},
                     const HttpOptions &options = {});
std::string postJson(const std::string &url, const std::string &auth,
                     const nlohmann::json &payload,
                     const std::atomic_bool *stop,
                     const LineHandler &line = {},
                     const HttpOptions &options = {});
