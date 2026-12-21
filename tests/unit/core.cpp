#include "providers/chat_payload.h"
#include "storage/store.h"
#include "storage/tasks.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>
#include <stdexcept>
#ifndef _WIN32
#include <sys/stat.h>
#endif

static void checkTaskLog() {
  using json = nlohmann::json;
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  auto root = std::filesystem::temp_directory_path() /
             ("skink-task-log-test-" + std::to_string(stamp));
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  TaskLog log;
  log.create(root.string(), "native-1", "native", "fixture");

  // RFC 9562 UUIDv7, lowercase: version nibble 7, variant bits 10xx.
  static const std::regex uuid(
      "[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}");
  if (!std::regex_match(log.identifier, uuid))
    throw std::runtime_error("identifier is not a lowercase UUIDv7: " +
                             log.identifier);

  auto path = TaskLog::logPath(root.string(), "native-1");
  {
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in, line))
      throw std::runtime_error("no header line");
    auto header = json::parse(line);
    if (header.at("type") != "task" || header.at("version") != 1 ||
        header.at("identifier") != log.identifier ||
        !header.contains("created_at") ||
        header.at("provenance").at("providerId") != "native" ||
        header.at("provenance").at("modelId") != "fixture")
      throw std::runtime_error("malformed task log header");
  }
#ifndef _WIN32
  struct stat info{};
  if (stat(path.c_str(), &info) != 0 || (info.st_mode & 0077) != 0)
    throw std::runtime_error("task log is not owner-only");
#endif

  // Buffered text is coalesced into exactly one event, flushed only when
  // another event is appended (never one event per chunk).
  log.turnStart("hello");
  log.text("one ");
  log.text("two ");
  log.text("three");
  log.toolCall("tool-1", "pages__x_page__y", "other", json::object());
  log.toolStatus("tool-1", "completed");
  log.turnEnd("end_turn");

  auto events = log.readEvents();
  std::vector<std::string> types;
  for (auto &e : events)
    types.push_back(e.at("type").get<std::string>());
  std::vector<std::string> expected = {"turn_start", "text",     "tool_call",
                                       "tool_status", "turn_end"};
  if (types != expected)
    throw std::runtime_error("task log did not coalesce streamed text");
  if (events[1].at("text") != "one two three")
    throw std::runtime_error("coalesced text lost or reordered a chunk");
  int seq = 0;
  for (auto &e : events) {
    if (e.at("seq").get<int>() != ++seq)
      throw std::runtime_error("task log events are not in seq order");
    if (!e.contains("at"))
      throw std::runtime_error("task log event missing its timestamp");
  }

  // Reopening continues the sequence rather than restarting it.
  TaskLog reopened;
  reopened.open(root.string(), "native-1");
  if (reopened.identifier != log.identifier)
    throw std::runtime_error("reopened log lost its identifier");
  reopened.turnEnd("failed");
  auto after = reopened.readEvents();
  if (after.size() != events.size() + 1 ||
      after.back().at("seq").get<int>() != static_cast<int>(after.size()))
    throw std::runtime_error("reopened log did not continue its sequence");

  TaskLog::erase(root.string(), "native-1");
  if (std::filesystem::exists(path))
    throw std::runtime_error("erase left the task log behind");

  std::filesystem::remove_all(root);
}

int main() {
  checkTaskLog();
  ChatStore store;
  auto key = store.create("native", "/one");
  if (key != "native-1" || !store.turns(key, "/one").empty() ||
      !store.list({}, {}).empty())
    throw std::runtime_error("new chats must stay out of history");
  bool rejected = false;
  try {
    store.turns(key, "/two");
  } catch (const std::runtime_error &) {
    rejected = true;
  }
  if (!rejected)
    throw std::runtime_error("cross-directory replay");

  std::vector<common_chat_msg> history(2);
  history[0].role = "assistant";
  history[0].tool_calls.emplace_back();
  auto &call = history[0].tool_calls.front();
  call.id = "call-1";
  call.name = "read";
  call.arguments = "{}";
  history[1].role = "tool";
  history[1].tool_call_id = call.id;
  history[1].content = "result";
  ChatPayload payload({key, history, {}, {}});
  if (payload.messages.at(0).at("tool_calls").at(0).at("id") != call.id ||
      payload.messages.at(1).at("tool_call_id") != call.id)
    throw std::runtime_error("tool result lost its call ID");
}
