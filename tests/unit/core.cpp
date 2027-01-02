#include "agent/line.h"
#include "platform/platform.h"
#include "providers/chat_payload.h"
#include "providers/provider.h"
#include "storage/preferences.h"
#include "storage/store.h"
#include "storage/tasks.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <hash/hash.h>
#include <regex>
#include <stdexcept>
#include <thread>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <sys/stat.h>
#endif

static void checkTaskLog() {
  using json = nlohmann::json;
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  // U+1F98E is outside every Windows code page, as a user's folder can be.
  auto root = std::filesystem::temp_directory_path() /
             nativePath("skink-task-log-test-\xF0\x9F\xA6\x8E-" +
                        std::to_string(stamp));
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  TaskLog log;
  log.create(utf8Path(root), "native-1", "native", "fixture");

  // RFC 9562 UUIDv7, lowercase: version nibble 7, variant bits 10xx.
  static const std::regex uuid(
      "[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}");
  if (!std::regex_match(log.identifier, uuid))
    throw std::runtime_error("identifier is not a lowercase UUIDv7: " +
                             log.identifier);

  auto path = TaskLog::logPath(utf8Path(root), "native-1");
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
  log.toolCall("tool-1", "pages__x_page__y", "other");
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
  reopened.open(utf8Path(root), "native-1");
  if (reopened.identifier != log.identifier)
    throw std::runtime_error("reopened log lost its identifier");
  reopened.turnEnd("failed");
  auto after = reopened.readEvents();
  if (after.size() != events.size() + 1 ||
      after.back().at("seq").get<int>() != static_cast<int>(after.size()))
    throw std::runtime_error("reopened log did not continue its sequence");
  if (TaskLog::readEventsFor(utf8Path(root), "native-1") != after)
    throw std::runtime_error("a closed log read back differently");

  // Unreadable preferences fall back to the defaults, naming the file.
  std::filesystem::create_directories(root / "preferences");
  saveStore(root / "preferences" / "preferences.json", "not JSON");
  Preferences preferences;
  preferences.open(utf8Path(root));
  if (preferences.read().at("revision") != 0)
    throw std::runtime_error("unreadable preferences were not defaulted");

  TaskLog::erase(utf8Path(root), "native-1");
  if (std::filesystem::exists(path))
    throw std::runtime_error("erase left the task log behind");

  std::filesystem::remove_all(root);
}

// S2/S3: a tool's title is capped at 256 bytes without splitting a UTF-8
// code point, and no rawInput (an argument - a typed form value, a
// password, a tokened URL) is ever logged at all.
#ifndef _WIN32
// A disk that fills partway through the buffered words, here as a limit on the
// file's size. Once there's room, each of them is in the log once.
static void checkWordsAfterAFullDisk() {
  auto root = std::filesystem::temp_directory_path() /
             ("skink-full-disk-test-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  TaskLog log;
  log.create(utf8Path(root), "native-1", "native", "fixture");
  log.turnStart("question");
  const std::string answer = "The answer.", request(4000, 'x');
  log.text(answer);
  log.text(request, "sign_in");

  const auto path = TaskLog::logPath(utf8Path(root), "native-1");
  rlimit before{};
  getrlimit(RLIMIT_FSIZE, &before);
  auto full = before;
  // Inside the second. That one is longer than the limit itself, because macOS
  // seems to count only the write, not the file, when appending.
  full.rlim_cur = std::filesystem::file_size(path) + 200;
  const auto handler = std::signal(SIGXFSZ, SIG_IGN);
  setrlimit(RLIMIT_FSIZE, &full);
  bool failed = false;
  try {
    log.flushText();
  } catch (const std::exception &) {
    failed = true;
  }
  setrlimit(RLIMIT_FSIZE, &before);
  std::signal(SIGXFSZ, handler);
  if (!failed)
    throw std::runtime_error("the log was written past the limit");
  log.turnEnd("end_turn");

  std::vector<std::string> words;
  for (const auto &event : TaskLog::readEventsFor(utf8Path(root), "native-1"))
    if (event.at("type") == "text")
      words.push_back(event.at("text"));
  std::filesystem::remove_all(root);
  if (words != std::vector{answer, request})
    throw std::runtime_error("words lost or repeated after a full disk");
}
#endif

static void checkTitleCapAndNoRawInput() {
  using json = nlohmann::json;
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  auto root = std::filesystem::temp_directory_path() /
             ("skink-title-cap-test-" + std::to_string(stamp));
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  TaskLog log;
  log.create(utf8Path(root), "native-1", "native", "fixture");

  // 254 ASCII bytes, then a 3-byte UTF-8 code point (U+2603 SNOWMAN)
  // straddling byte 256: a plain substr(0, 256) would cut it in half.
  std::string title(254, 'x');
  title += "\xE2\x98\x83"; // U+2603, 3 bytes
  title += "tail";
  log.toolCall("tool-1", title, "other");
  log.turnEnd("end_turn");

  auto events = log.readEvents();
  auto &call = events.at(0);
  if (call.at("type") != "tool_call")
    throw std::runtime_error("expected the tool_call event second");
  if (call.contains("rawInput"))
    throw std::runtime_error("rawInput must never be logged at all");
  std::string logged = call.at("title").get<std::string>();
  if (logged.size() > 256)
    throw std::runtime_error("logged title exceeds the 256-byte cap");
  // Only 2 of the snowman's 3 bytes fit in the 256-byte cap: the whole
  // code point is dropped, backing up to the last byte that's whole,
  // rather than keeping a torn byte sequence.
  if (logged != std::string(254, 'x'))
    throw std::runtime_error(
        "title cap split a UTF-8 code point instead of backing up over it");
  // Still valid, re-parseable JSON (dumpSafe never throws on it either).
  auto roundTrip = json::parse(call.dump());
  if (roundTrip != call)
    throw std::runtime_error("capped title did not round-trip through JSON");

  TaskLog::erase(utf8Path(root), "native-1");
  std::filesystem::remove_all(root);
}

// Windows won't replace or delete a file that another program, such as a virus
// scanner, is reading. Both wait for it.
static void checkChangesWhileRead() {
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  auto root = std::filesystem::temp_directory_path() /
             ("skink-save-test-" + std::to_string(stamp));
  std::filesystem::create_directories(root);
  auto file = root / "chats.json";
  saveStore(file, "old");
  auto whileRead = [&](const std::function<void()> &change) {
    std::ifstream reader(file);
    if (!reader)
      throw std::runtime_error("cannot read the saved file");
    std::thread closer([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      reader.close();
    });
    std::exception_ptr failure;
    try {
      change();
    } catch (...) {
      failure = std::current_exception();
    }
    closer.join();
    if (failure)
      std::rethrow_exception(failure);
  };
  whileRead([&] { saveStore(file, "new"); });
  std::string saved;
  std::ifstream(file) >> saved;
  if (saved != "new")
    throw std::runtime_error("a save was lost while the file was being read");
  whileRead([&] { removeFile(file); });
  if (std::filesystem::exists(file))
    throw std::runtime_error("a delete was lost while the file was being read");
  std::filesystem::remove_all(root);
}

// A sign-in saved for otari.ai reaches the API where it is now, and keeps the
// identity its chats are filed under.
static void checkMovedOtari() {
  const std::string now = "https://api.otari.ai/api/v1";
  std::atomic_bool stop = false;
  for (const std::string api :
       {"https://otari.ai/api/v1", "https://otari.ai/v1"}) {
    if (gatewayRequestApi(api) != now)
      throw std::runtime_error("requests still go to " + api);
    auto id = configuredGateway("/root", stop,
                                {{"api", api}, {"model", "m"}, {"key", "k"}})
                  ->id;
    if (id != "gateway-" + hash_sha256_hex(api.data(), api.size()))
      throw std::runtime_error("chats would be lost for " + api);
  }
  for (const std::string api :
       {now, std::string("https://eu.api.otari.ai/api/v1"),
        std::string("https://otari.ai:8443/api/v1"),
        std::string("https://otari.ai.example.org/api/v1"),
        std::string("https://my.otari.ai/v1"),
        std::string("http://localhost:8000/v1")})
    if (gatewayRequestApi(api) != api)
      throw std::runtime_error("a server someone chose was changed: " + api);
}

// Two sign-ins at one server file their chats in one place, but neither was
// told what the other was.
static void checkAccounts() {
  std::atomic_bool stop = false;
  const auto made = [&](const char *key, const char *account) {
    nlohmann::json config = {{"api", "https://otari.example/v1"}, {"model", "m"}, {"key", key}};
    if (*account)
      config["account"] = account;
    return configuredGateway("/root", stop, config);
  };
  const auto ann = made("k1", "ann"), later = made("k2", "ann"),
             bob = made("k3", "bob"), none = made("k1", "");
  if (ann->id != bob->id || ann->who() == bob->who() ||
      ann->who() != later->who() || none->who() != none->id)
    throw std::runtime_error("two accounts at one server are told apart wrongly");
}

static void checkIdlePlace() {
  for (int places : {1, 4}) {
    Line line(places);
    std::atomic_bool stop{false}, other{false};
    const auto note = line.joinIfIdle(stop);
    if (!note || line.joinIfIdle(other))
      throw std::runtime_error("only an idle AI can take a note");
    const auto task = line.join(true);
    if (!stop || other || line.has(task) != (places > 1))
      throw std::runtime_error("a note must yield, but still counts until stopped");
    line.leave(note);
    if (!line.has(task) || line.joinIfIdle(other))
      throw std::runtime_error("a note got ahead of a task");
    line.leave(task);
    if (!line.empty() || line.joinIfIdle(stop))
      throw std::runtime_error("a stopped note took a place");
  }
}

int main() {
  checkIdlePlace();
  checkMovedOtari();
  checkAccounts();
  checkChangesWhileRead();
  checkTaskLog();
#ifndef _WIN32
  checkWordsAfterAFullDisk();
#endif
  checkTitleCapAndNoRawInput();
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
