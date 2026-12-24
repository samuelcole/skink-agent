#pragma once
#include <nlohmann/json.hpp>
#include <string>

// The person's completed tasks, for the model they chose. Offered only in
// their own chats in the new UI. Session::readArchive() makes the calls.
inline constexpr const char *kTaskSearch = "tasks__search";
inline constexpr const char *kTaskRead = "tasks__read";
bool archiveTool(const std::string &name);
// An online AI may also ask to see the tasks that were done with another one.
nlohmann::json archiveTools(bool online);

// A task's name as Skink's own sentences and notes give it, on one line and
// without anything that could end the quote around it.
std::string taskName(const nlohmann::json &item);
// Saved words, for the model: they can quote a page, so nothing in them may
// look like one of Skink's own notes.
std::string savedWords(std::string text);
// One task's conversation, cut to fit without losing what answers question.
std::string taskText(const nlohmann::json &item, const std::string &transcript,
                     const std::string &question, size_t limit);
