#include "tasks.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <random>
#include <regex>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMaxTitle = 256;
constexpr size_t kMaxRawInput = 16 * 1024;

// A line that doesn't parse as JSON (a torn write, or garbage) is skipped,
// not thrown: one bad line must never make the rest of this log, or
// another session's own log, unreadable. Counted to stderr so it's not
// silent, never into the log itself.
bool parseLine(const string &line, const string &path, json &out) {
  try {
    out = json::parse(line);
    return true;
  } catch (...) {
    cerr << "skink-agent: skipping a malformed task log line in " << path
        << endl;
    return false;
  }
}
} // namespace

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

string TaskLog::mintIdentifier() {
  using namespace chrono;
  uint64_t ms =
      duration_cast<milliseconds>(system_clock::now().time_since_epoch())
          .count();
  static thread_local mt19937_64 engine{random_device{}()};
  uniform_int_distribution<uint64_t> dist;
  uint64_t randA = dist(engine) & 0xFFFull;
  uint64_t randB = dist(engine) & 0x3FFFFFFFFFFFFFFFull;
  unsigned char b[16];
  b[0] = (ms >> 40) & 0xFF;
  b[1] = (ms >> 32) & 0xFF;
  b[2] = (ms >> 24) & 0xFF;
  b[3] = (ms >> 16) & 0xFF;
  b[4] = (ms >> 8) & 0xFF;
  b[5] = ms & 0xFF;
  b[6] = 0x70 | ((randA >> 8) & 0x0F);
  b[7] = randA & 0xFF;
  b[8] = 0x80 | ((randB >> 56) & 0x3F);
  b[9] = (randB >> 48) & 0xFF;
  b[10] = (randB >> 40) & 0xFF;
  b[11] = (randB >> 32) & 0xFF;
  b[12] = (randB >> 24) & 0xFF;
  b[13] = (randB >> 16) & 0xFF;
  b[14] = (randB >> 8) & 0xFF;
  b[15] = randB & 0xFF;
  char out[37];
  snprintf(out, sizeof out,
          "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%"
          "02x",
          b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
          b[11], b[12], b[13], b[14], b[15]);
  return out;
}

filesystem::path TaskLog::logPath(const string &root, const string &session) {
  // sessionId can come straight from a client (session/load). Validate its
  // shape before it ever reaches a filesystem path: no separators, no "..".
  static const regex key("[A-Za-z0-9._:-]{1,128}");
  require(regex_match(session, key) && session.find("..") == string::npos);
  return nativePath(root) / "tasks" / (session + ".jsonl");
}

void TaskLog::erase(const string &root, const string &session) {
  filesystem::remove(logPath(root, session));
}

json TaskLog::readHeaderFor(const string &root, const string &session) {
  auto p = logPath(root, session);
  if (!filesystem::exists(p))
    return json();
  ifstream in(p);
  string line;
  json header;
  if (!getline(in, line) || line.empty() || !parseLine(line, p.string(), header))
    return json();
  return header;
}

vector<json> TaskLog::readEventsFor(const string &root,
                                    const string &session) {
  vector<json> events;
  auto p = logPath(root, session);
  if (!filesystem::exists(p))
    return events;
  ifstream in(p);
  string line;
  bool first = true;
  while (getline(in, line)) {
    if (line.empty())
      continue;
    if (first) {
      first = false;
      continue;
    }
    json event;
    if (parseLine(line, p.string(), event))
      events.push_back(std::move(event));
  }
  return events;
}

void TaskLog::create(const string &root, const string &session,
                     const string &providerId, const string &modelId) {
  path = logPath(root, session);
  require(!filesystem::exists(path));
  textBuffer.clear();
  sequence = 0;
  identifier = mintIdentifier();
  json header = {{"type", "task"},
                 {"version", 1},
                 {"identifier", identifier},
                 {"created_at", now()},
                 {"provenance",
                  {{"providerId", providerId}, {"modelId", modelId}}}};
  appendStore(path, header.dump() + "\n");
}

void TaskLog::open(const string &root, const string &session) {
  path = logPath(root, session);
  textBuffer.clear();
  require(filesystem::exists(path));
  ifstream in(path);
  string line;
  bool first = true;
  int maxSeq = 0;
  json header;
  while (getline(in, line)) {
    if (line.empty())
      continue;
    if (first) {
      // The header itself must be readable: without it there is no
      // identifier or provenance to open this log as.
      header = json::parse(line);
      first = false;
      continue;
    }
    json obj;
    if (!parseLine(line, path.string(), obj))
      continue;
    if (obj.contains("seq") && obj.at("seq").is_number_integer())
      maxSeq = max(maxSeq, obj.at("seq").get<int>());
  }
  require(!first);
  identifier = header.at("identifier").get<string>();
  sequence = maxSeq;
}

void TaskLog::append(json event) {
  lock_guard lock(*guard);
  event["seq"] = ++sequence;
  event["at"] = now();
  appendStore(path, event.dump() + "\n");
}

void TaskLog::text(const string &chunk) {
  lock_guard lock(*guard);
  textBuffer += chunk;
}

void TaskLog::flushText() {
  string pending;
  {
    lock_guard lock(*guard);
    pending.swap(textBuffer);
  }
  if (!pending.empty())
    append({{"type", "text"}, {"text", pending}});
}

void TaskLog::turnStart(const string &question) {
  flushText();
  append({{"type", "turn_start"}, {"question", question}});
}

void TaskLog::toolCall(const string &toolCallId, const string &title,
                       const string &kind, const json &rawInput) {
  flushText();
  string loggedTitle =
      title.size() > kMaxTitle ? title.substr(0, kMaxTitle) : title;
  auto serialized = rawInput.dump();
  json loggedInput = serialized.size() > kMaxRawInput
      ? json{{"_truncated", true}, {"bytes", serialized.size()}}
      : rawInput;
  append({{"type", "tool_call"},
         {"toolCallId", toolCallId},
         {"title", loggedTitle},
         {"kind", kind},
         {"rawInput", loggedInput}});
}

void TaskLog::toolStatus(const string &toolCallId, const string &status) {
  flushText();
  append(
      {{"type", "tool_status"}, {"toolCallId", toolCallId}, {"status", status}});
}

void TaskLog::permissionOpen(const string &requestId,
                             const string &toolCallId) {
  flushText();
  append({{"type", "permission_open"},
         {"requestId", requestId},
         {"toolCallId", toolCallId}});
}

void TaskLog::permissionClose(const string &requestId,
                              const string &outcome) {
  flushText();
  append(
      {{"type", "permission_close"}, {"requestId", requestId}, {"outcome", outcome}});
}

void TaskLog::turnEnd(const string &stopReason) {
  flushText();
  append({{"type", "turn_end"}, {"stopReason", stopReason}});
}

void TaskLog::receiptTurn(const string &controlId, const string &question,
                          const string &answer) {
  flushText();
  append({{"type", "turn_start"},
         {"question", question},
         {"echo", false},
         {"controlId", controlId}});
  append({{"type", "text"}, {"text", answer}});
  append({{"type", "turn_end"}, {"stopReason", "end_turn"}});
}

bool TaskLog::hasReceipt(const string &controlId) const {
  for (auto &e : readEvents())
    if (e.value("type", "") == "turn_start" &&
        e.value("controlId", "") == controlId)
      return true;
  return false;
}

vector<json> TaskLog::readEvents() const {
  lock_guard lock(*guard);
  vector<json> events;
  if (path.empty() || !filesystem::exists(path))
    return events;
  ifstream in(path);
  string line;
  bool first = true;
  while (getline(in, line)) {
    if (line.empty())
      continue;
    if (first) {
      first = false;
      continue;
    }
    json event;
    if (parseLine(line, path.string(), event))
      events.push_back(std::move(event));
  }
  return events;
}
