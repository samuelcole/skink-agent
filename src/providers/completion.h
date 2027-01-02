#pragma once
#include "provider.h"
#include <stdexcept>
class Inference;
// An online model that finished without a word or a tool call.
struct EmptyReply : std::runtime_error {
  EmptyReply() : runtime_error("Invalid or interrupted response") {}
};
// An online service that answered and said no: a model it doesn't have, a key it
// doesn't take, a request it can't use, or one more than its limit. The same
// request won't work again now, as it may when the service can't be reached.
struct Refused : std::runtime_error {
  enum class Reason { model, key, limit, credit };
  const Reason reason;
  const long retryAfter;
  explicit Refused(Reason reason, long retryAfter = 0)
      : runtime_error("The service refused the request"), reason(reason),
        retryAfter(retryAfter) {}
};
// The person left the account this connection was for, so it's never used again.
struct SignedOut : std::runtime_error {
  SignedOut() : runtime_error("The account was left") {}
};
common_chat_msg chatCompletion(const Generation &step,
                               const std::atomic_bool &stopped,
                               const std::string &url, const std::string &model,
                               const std::string &key, Inference *local,
                               bool background = false,
                               std::atomic_bool *omitTemperature = nullptr,
                               const std::atomic_bool *left = nullptr,
                               bool officialOtari = false);

inline constexpr const char *kNothingToAdd = "Nothing to add.";
inline constexpr const char *kNoAnswerReply =
    "There was no answer, so Skink stopped there.";
// Stands in for an empty local reply after a tool result. Names the site when
// pages__webpane_open showed a page. Failed, denied and cancelled opens never
// get here: pages.cpp answers those with terminalReply.
std::string noToolSummaryReply(const common_chat_msg &lastTool);
