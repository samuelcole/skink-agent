#pragma once
#include <nlohmann/json.hpp>
#include <string>

// The items, out of those given, that hold every word of the query in their
// name or their chat, the last finished first. One whose own name doesn't
// hold them all carries a `match`: who said the words, and a few of them.
// It reads the task logs, so it finds chats of every provider.
nlohmann::json findItems(const nlohmann::json &items, const std::string &query,
                         const std::string &root);
