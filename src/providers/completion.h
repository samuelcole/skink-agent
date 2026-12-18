#pragma once
#include "provider.h"
class Inference;
common_chat_msg chatCompletion(const Generation &step,
                               const std::atomic_bool &stopped,
                               const std::string &url, const std::string &model,
                               const std::string &key, Inference *local);
