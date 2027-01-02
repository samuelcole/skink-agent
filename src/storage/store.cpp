#include "store.h"
#include "items.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <limits>
#include <regex>
#include <set>
#include <unicode.h>
#include <vector>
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
void diagnoseTurn(const string &root, TurnError kind, TurnStage stage) noexcept {
  static constexpr const char *kinds[] = {
      "unknown", "memory", "model_missing", "context_too_long", "refused",
      "signed_out", "http", "empty_reply", "no_space", "json", "system",
      "runtime", "logic", "allocation"};
  static constexpr const char *stages[] = {
      "worker", "start", "prepare", "catalog", "completion", "tool", "save", "reply"};
  static_assert(size(kinds) == size_t(TurnError::allocation) + 1);
  static_assert(size(stages) == size_t(TurnStage::reply) + 1);
  const auto error = kinds[size_t(kind)], step = stages[size_t(stage)];
  fprintf(stderr, "skink-agent: turn failed kind=%s stage=%s\n", error, step);
  try {
    appendDiagnostic(nativePath(root) / "turn-errors.log",
                     now() + " kind=" + error + " stage=" + step + "\n");
  } catch (...) {
    // A failed diagnostic write must not suppress the original reply.
  }
}

json ChatStore::info(const string &key, const json &defaults) const {
  lock_guard lock(guard);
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
                       const string &answer, bool recalled,
                       const string &ending,
                       const vector<string> &recalledIds) {
  const auto lock = forChange();
  auto next = sessions;
  auto &entry = next.at(sid);
  entry["turns"].push_back({{"user", question}, {"assistant", answer}});
  // Keep the disclosure requirement across reloads, never the recall block.
  if (recalled)
    entry["turns"].back()["recalled"] = true;
  // In the same write as the answer, so a crash can't leave one without the other.
  if (!ending.empty())
    entry["turns"].back()["stopReason"] = ending;
  if (!recalledIds.empty())
    entry["turns"].back()["recalledIds"] = recalledIds;
  entry["updatedAt"] = now();
  persist(std::move(next));
}

vector<string> ChatStore::recalledIn(const json &turn) {
  vector<string> ids;
  if (const auto found = turn.find("recalledIds"); found != turn.end() && found->is_array())
    for (const auto &id : *found)
      if (id.is_string())
        ids.push_back(id);
  return ids;
}

vector<string> ChatStore::recalledIds(const string &key) const {
  lock_guard lock(guard);
  vector<string> ids;
  if (const auto found = sessions.find(key); found != sessions.end())
    for (const auto &turn : found->at("turns"))
      for (auto &id : recalledIn(turn))
        ids.push_back(std::move(id));
  return ids;
}

string ChatStore::ending(const filesystem::path &directory, const string &key,
                         size_t prior, const string &question) {
  ifstream in(directory / "chats.json", ios::binary);
  const auto saved = json::parse(in);
  const auto &turns = saved.at(key).at("turns");
  if (turns.size() != prior + 1 ||
      (!question.empty() && turns.back().at("user") != question))
    return "";
  return turns.back().value("stopReason", "");
}

void ChatStore::rename(const string &key, const string &title) {
  const auto lock = forChange();
  require(title.find_first_not_of(" \t\r\n") != string::npos &&
          title.find_first_of("\r\n\0", 0, 3) == string::npos);
  auto next = sessions;
  next.at(key)["title"] = title;
  persist(std::move(next));
}

void ChatStore::erase(const string &key) {
  const auto lock = forChange();
  auto next = sessions;
  require(next.erase(key) == 1);
  persist(std::move(next));
}

// For a change. A removal that couldn't be undone is undone first, or undoing
// it later would put its older copy over what's saved now. It can fail while
// this waits for the guard, so it's asked again then. The list's lock comes
// before this guard and before the locks a turn saves its answer with, so it's
// never waited for here, only tried for a while: Stop waits for a turn that
// is saving. Throws then, and NoSpace while there's still no room.
unique_lock<recursive_mutex> ChatStore::forChange() {
  for (;;) {
    if (interrupted)
      journal.recoverPending(Items::kLongestWait);
    unique_lock lock(guard);
    if (!interrupted || !journal.removalPending()) {
      interrupted = false;
      return lock;
    }
  }
}

void ChatStore::waitForList(const atomic_bool &stop) const {
  while (mustWait() && !stop)
    try {
      journal.recoverPending(chrono::milliseconds(100));
    } catch (const Items::Held &) {
    }
}

void ChatStore::persist(json next) {
  saveStore(storePath, next.dump());
  sessions.swap(next);
}
void ChatStore::open(const char *dir, const Items &items,
                     chrono::steady_clock::duration longest) {
  lock_guard lock(guard);
  require(dir && *dir);
  journal = items;
  auto directory = nativePath(dir);
  lockStore(directory, [&] {
    // A removal may have been interrupted while we chose this provider.
    // Once we hold its lock no new removal can move this store aside.
    items.recoverPending(longest);
    load(directory);
  });
}

void ChatStore::load(const filesystem::path &directory) {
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

static string foldAscii(string text) {
  for (auto &c : text)
    if (c >= 'A' && c <= 'Z')
      c += 'a' - 'A';
  return text;
}

static bool matchesTranscript(const json &turns, const vector<string> &terms) {
  if (terms.empty())
    return true;
  for (const auto &turn : turns)
    for (const auto *role : {"user", "assistant"}) {
      auto text = foldAscii(turn.at(role).get<string>());
      for (const auto &term : terms)
        if (text.find(term) != string::npos)
          return true;
    }
  return false;
}

// Rust's split_whitespace uses the Unicode White_Space property.
static bool separator(uint32_t c) {
  return (c >= 9 && c <= 13) || c == 32 || c == 0x85 || c == 0xa0 ||
         c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 ||
         c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

static vector<string> keywords(const string &query) {
  vector<string> terms;
  size_t start = 0;
  for (size_t offset = 0; offset < query.size();) {
    auto cp = common_parse_utf8_codepoint(query, offset);
    require(cp.status == utf8_parse_result::SUCCESS);
    if (separator(cp.codepoint)) {
      if (start < offset)
        terms.push_back(foldAscii(query.substr(start, offset - start)));
      start = offset + cp.bytes_consumed;
    }
    offset += cp.bytes_consumed;
  }
  if (start < query.size())
    terms.push_back(foldAscii(query.substr(start)));
  return terms;
}

json ChatStore::list(const json &p, const json &defaults) const {
  lock_guard lock(guard);
  vector<string> terms;
  if (p.contains("_meta") && p.at("_meta").contains("query"))
    terms = keywords(p.at("_meta").at("query").get_ref<const string &>());

  json list = json::array();
  for (const auto &[key, entry] : sessions.items())
    if (!entry.at("turns").empty() &&
        (!p.contains("cwd") || p.at("cwd") == entry.at("cwd")) &&
        matchesTranscript(entry.at("turns"), terms))
      list.push_back(info(key, defaults));
  return list;
}
void ChatStore::markStarted(const string &key) {
  const auto lock = forChange();
  auto &entry = sessions.at(key);
  if (entry.value("started", false))
    return;
  auto next = sessions;
  next.at(key)["started"] = true;
  if (!storePath.empty())
    persist(std::move(next));
  else
    sessions.swap(next);
}

json ChatStore::emptyEntries(const json &p, const json &defaults) const {
  lock_guard lock(guard);
  json list = json::array();
  for (const auto &[key, entry] : sessions.items())
    if (entry.value("started", false) && entry.at("turns").empty() &&
        (!p.contains("cwd") || p.at("cwd") == entry.at("cwd")))
      list.push_back(info(key, defaults));
  return list;
}
json ChatStore::turns(const string &key, const string &cwd) const {
  lock_guard lock(guard);
  const auto &entry = sessions.at(key);
  require(entry.at("cwd") == cwd);
  return entry.at("turns");
}
string ChatStore::mintKey(const string &providerId) {
  lock_guard lock(guard);
  require(sequence < numeric_limits<uint64_t>::max());
  auto number = to_string(sequence + 1);
  if (!storePath.empty())
    saveStore(storePath.parent_path() / "chat-sequence", number);
  ++sequence;
  string key = providerId + "-" + number;
  require(!sessions.contains(key));
  return key;
}

void ChatStore::insert(const string &key, const string &providerId,
                       const string &cwd) {
  const auto lock = forChange();
  require(!sessions.contains(key));
  // Built the same way mintKey() built this key, so this is just that
  // call's own suffix again, not a second source of truth for it.
  string number = key.substr(providerId.size() + 1);
  auto stamp = now();
  auto next = sessions;
  next[key] = {{"cwd", cwd},
              {"title", "Native chat " + number},
              {"createdAt", stamp},
              {"updatedAt", stamp},
              {"turns", json::array()}};
  // Persisted immediately, not only once a turn commits: a task log can
  // outlive a turn that never finished (a crash mid-turn), and a later
  // load must still find the session that log belongs to. (A store with
  // no path, as in a unit test that never calls open(), stays in memory
  // only, same as before.)
  if (!storePath.empty())
    persist(std::move(next));
  else
    sessions.swap(next);
}

string ChatStore::create(const string &providerId, const string &cwd) {
  string key = mintKey(providerId);
  insert(key, providerId, cwd);
  return key;
}

// A completed client action is a receipt, never a tool invocation or a
// model-authored reply supplied by the client.
string ChatStore::receipt(string action) {
  static const regex control(
      "zoom_(in|out|reset)|scroll_(up|down)_(bit|page|end)|"
      "play|pause|mute|unmute|back|forward");
  require(action.size() <= 24 && regex_match(action, control));
  replace(action.begin(), action.end(), '_', ' ');
  return "Shortcut · " + action;
}

void ChatStore::importControls(const string &key, const json &items) {
  const auto lock = forChange();
  require(items.is_array() && items.size() <= 64);
  auto next = sessions;
  auto &entry = next.at(key);
  auto &turns = entry.at("turns");
  static const regex uuid("[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}");
  // One scan to build the existing set, not one re-scan of all turns per
  // imported item (up to 64 of them): O(turns + items), not O(turns *
  // items).
  set<string> existing;
  for (const auto &turn : turns)
    if (turn.contains("controlId"))
      existing.insert(turn.at("controlId").get<string>());
  for (const auto &item : items) {
    string id = item.at("id"), words = item.at("words");
    auto answer = receipt(item.at("action"));
    require(id.size() == 36 && regex_match(id, uuid) && !words.empty() &&
            words.size() <= 512);
    if (!existing.insert(id).second)
      continue;
    turns.push_back(
        {{"user", words}, {"assistant", answer}, {"controlId", id}});
    entry["updatedAt"] = now();
  }
  if (turns.size() != sessions.at(key).at("turns").size())
    persist(std::move(next));
}
