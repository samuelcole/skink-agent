#pragma once
#include <atomic>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>

using LineHandler = std::function<void(std::string)>;
std::string postJson(const std::string &url, const std::string &auth,
                     const nlohmann::json &payload,
                     const std::atomic_bool *stop,
                     const std::string &socket = {},
                     const LineHandler &line = {});
