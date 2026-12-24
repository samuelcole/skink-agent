#pragma once
#include "providers/provider.h"

// Shared wire format for adapters that accept Chat Completions messages.
struct ChatPayload {
  nlohmann::json messages = nlohmann::json::array();
  nlohmann::json tools = nlohmann::json::array();
  explicit ChatPayload(const Generation &step);
};
