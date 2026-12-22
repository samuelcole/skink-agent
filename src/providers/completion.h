#pragma once
#include "provider.h"
class Inference;
common_chat_msg chatCompletion(const Generation &step,
                               const std::atomic_bool &stopped,
                               const std::string &url, const std::string &model,
                               const std::string &key, Inference *local);

// What chatCompletion() shows in place of an empty local-model reply, given
// the tool-role message it stopped right after. A successful
// pages__webpane_open is named plainly; anything else (including a
// malformed or url-less result) keeps the original generic line. A failed,
// denied, cancelled or expired open never reaches this: pages.cpp answers
// those itself (terminalReply) before the next completion call is made.
std::string noToolSummaryReply(const common_chat_msg &lastTool);
