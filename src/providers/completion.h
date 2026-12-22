#pragma once
#include "provider.h"
class Inference;
common_chat_msg chatCompletion(const Generation &step,
                               const std::atomic_bool &stopped,
                               const std::string &url, const std::string &model,
                               const std::string &key, Inference *local);

// Stands in for an empty local reply after a tool result. Names the site when
// pages__webpane_open showed a page. Failed, denied and cancelled opens never
// get here: pages.cpp answers those with terminalReply.
// Stands in for a local model's empty reply after a tool.
inline constexpr const char *kNothingToAdd = "I don't have anything to add.";
std::string noToolSummaryReply(const common_chat_msg &lastTool);
