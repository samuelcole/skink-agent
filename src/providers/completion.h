#pragma once
#include "provider.h"
#include <stdexcept>
class Inference;
// An online model that finished without a word or a tool call.
struct EmptyReply : std::runtime_error {
  EmptyReply() : runtime_error("Invalid or interrupted response") {}
};
common_chat_msg chatCompletion(const Generation &step,
                               const std::atomic_bool &stopped,
                               const std::string &url, const std::string &model,
                               const std::string &key, Inference *local,
                               bool background = false);

inline constexpr const char *kNothingToAdd = "I don't have anything to add.";
inline constexpr const char *kNoAnswerReply =
    "There was no answer, so Skink stopped there.";
// Stands in for an empty local reply after a tool result. Names the site when
// pages__webpane_open showed a page. Failed, denied and cancelled opens never
// get here: pages.cpp answers those with terminalReply.
std::string noToolSummaryReply(const common_chat_msg &lastTool);
