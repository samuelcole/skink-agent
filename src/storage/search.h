#pragma once
#include <nlohmann/json.hpp>
#include <string>

// The items, out of those given, that hold every word of the query in their
// name or their chat, the last finished first. One whose own name doesn't
// hold them all carries a `match`: who said the words, and a few of them.
// It reads the task logs, so it finds chats of every provider.
nlohmann::json findItems(const nlohmann::json &items, const std::string &query,
                         const std::string &root);

// The same for a model, which can't be held to the person's exact words: the
// five that hold the most of the query's, then the last finished. Each has
// `said`, the words around a match, if its chat holds one. An empty query gives
// the five finished last.
nlohmann::json searchTasks(const nlohmann::json &items, const std::string &query,
                           const std::string &root);
// Who an item's chat was with: this provider alone, so it has seen all of it,
// or another one for some of it. Unknown if the log doesn't say, or can't be
// read.
enum class SaidTo { Same, Another, Unknown };
SaidTo saidTo(const std::string &provider, const std::string &root,
              const nlohmann::json &item);
// Whether an item's chat can tell which sites the person visited. Only the
// model on this computer may read it then. Where visits are on,
// also if its log can't be read.
bool tellsVisits(const std::string &root, const nlohmann::json &item);
// Everything said in an item's chat, a paragraph each, with the passages that
// were pointed at. Empty if there's none, or its log can't be read.
std::string taskTranscript(const std::string &root, const nlohmann::json &item);
