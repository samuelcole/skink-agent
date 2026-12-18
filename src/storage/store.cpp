#include "store.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <charconv>
#include <ctime>
#include <limits>
#include <fstream>
using namespace std;
using json = nlohmann::json;
static string now() {
  time_t t = time(nullptr);
  tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &t);
#else
  gmtime_r(&t, &utc);
#endif
  char stamp[32];
  strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &utc);
  return stamp;
}
json ChatStore::info(const string &key, const json &defaults) const {
  const auto &entry = sessions.at(key);
  auto count = entry.at("turns").size() * 2;
  return {{"sessionId", key},
          {"cwd", entry.at("cwd")},
          {"title", entry.at("title")},
          {"updatedAt", entry.at("updatedAt")},
          {"_meta",
           {{"providerId", defaults.at("providerId")},
            {"modelId", defaults.at("modelId")},
            {"sessionType", "user"},
            {"messageCount", count},
            {"createdAt", entry.at("createdAt")}}}};
}
// Only the committed transcript crosses a process boundary. In particular,
// never serialize the live tool history, server headers or approval state.
void ChatStore::commit(const string &sid, const string &question,
                       const string &answer) {
  auto next = sessions;
  auto &entry = next.at(sid);
  entry["turns"].push_back({{"user", question}, {"assistant", answer}});
  entry["updatedAt"] = now();
  persist(std::move(next));
}

void ChatStore::rename(const string &key, const string &title) {
  require(title.find_first_not_of(" \t\r\n") != string::npos &&
          title.find_first_of("\r\n\0", 0, 3) == string::npos);
  auto next = sessions;
  next.at(key)["title"] = title;
  persist(std::move(next));
}

void ChatStore::erase(const string &key) {
  auto next = sessions;
  require(next.erase(key) == 1);
  persist(std::move(next));
}

void ChatStore::persist(json next) {
  saveStore(storePath, next.dump());
  sessions.swap(next);
}
void ChatStore::open(const char *dir) {
  require(dir && *dir);
  auto directory = nativePath(dir);
  lockStore(directory);
  storePath = directory / "chats.json";
  if (filesystem::exists(storePath)) {
    sessions = json::parse(ifstream(storePath));
    require(sessions.is_object());
    for (const auto &[key, entry] : sessions.items()) {
      const char *end = key.data() + key.size();
      auto dash = key.rfind('-');
      require(dash != string::npos);
      uint64_t number;
      auto parsed = from_chars(key.data() + dash + 1, end, number);
      require(parsed.ec == errc{} && parsed.ptr == end);
      sequence = max(sequence, number);
    }
  }
  // Reserve IDs independently of transcripts, including when the newest
  // chat or every chat is deleted before the next launch.
  auto counter = directory / "chat-sequence";
  uint64_t reserved = 0;
  if (filesystem::exists(counter)) {
    auto saved = json::parse(ifstream(counter));
    require(saved.is_number_unsigned());
    reserved = saved.get<uint64_t>();
  }
  if (sequence > reserved)
    saveStore(counter, to_string(sequence));
  sequence = max(sequence, reserved);
}

json ChatStore::list(const json &p, const json &defaults) const {
  json list = json::array();
  for (const auto &[key, entry] : sessions.items())
    if (!entry.at("turns").empty() &&
        (!p.contains("cwd") || p.at("cwd") == entry.at("cwd")))
      list.push_back(info(key, defaults));
  return list;
}
const json &ChatStore::turns(const string &key, const string &cwd) const {
  const auto &entry = sessions.at(key);
  require(entry.at("cwd") == cwd);
  return entry.at("turns");
}
string ChatStore::create(const string &providerId, const string &cwd) {
  require(sequence < numeric_limits<uint64_t>::max());
  auto number = to_string(sequence + 1);
  if (!storePath.empty())
    saveStore(storePath.parent_path() / "chat-sequence", number);
  ++sequence;
  string key = providerId + "-" + number;
  require(!sessions.contains(key));
  auto stamp = now();
  sessions[key] = {{"cwd", cwd},
                   {"title", "Native chat " + number},
                   {"createdAt", stamp},
                   {"updatedAt", stamp},
                   {"turns", json::array()}};
  return key;
}
