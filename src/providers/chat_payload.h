#pragma once
#include "providers/provider.h"

// Shared wire format for adapters that accept Chat Completions messages.
struct ChatPayload {
  nlohmann::json messages = nlohmann::json::array();
  // Keeps the order a tool lists its arguments in: see orderedSchema().
  nlohmann::ordered_json tools = nlohmann::ordered_json::array();
  explicit ChatPayload(const Generation &step);
};
