#include "tasks.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <random>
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
  if (!getline(in, line) || line.empty())
    return json();
  return json::parse(line);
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
    events.push_back(json::parse(line));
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
    auto obj = json::parse(line);
    if (first) {
      header = obj;
      first = false;
      continue;
    }
    maxSeq = obj.at("seq").get<int>();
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
  append({{"type", "tool_call"},
         {"toolCallId", toolCallId},
         {"title", title},
         {"kind", kind},
         {"rawInput", rawInput}});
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
    events.push_back(json::parse(line));
  }
  return events;
}
