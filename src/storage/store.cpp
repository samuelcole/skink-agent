#include "store.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <ctime>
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
  }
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
  auto number = to_string(sessions.size() + 1);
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
