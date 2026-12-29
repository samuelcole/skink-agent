#include "tasks.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <regex>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMaxTitle = 256; // bytes, not characters

// Truncates to at most maxBytes bytes without splitting a UTF-8 code
// point: backs up over any trailing continuation bytes (10xxxxxx) a
// plain substr(0, maxBytes) could otherwise leave dangling.
string utf8SafeTruncate(const string &text, size_t maxBytes) {
  if (text.size() <= maxBytes)
    return text;
  size_t cut = maxBytes;
  while (cut > 0 &&
        (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
    --cut;
  return text.substr(0, cut);
}

// Never throws on invalid UTF-8 (a title or question can carry anything
// a page or a person typed): replaces an invalid byte sequence with
// U+FFFD rather than raising, for every line this log writes.
string dumpSafe(const json &value) {
  return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

// A line that doesn't parse as JSON (a torn write, or garbage), or that
// parses but isn't itself a well-formed event (an object with a string
// "type"), is skipped, not thrown: one bad line must never make the rest
// of this log, or another session's own log, unreadable. Counted to
// stderr so it's not silent, never into the log itself - except when
// quiet is set (the file's very last line, with no closing newline after
// it: a process that died mid-write, the routine and expected case, not
// worth a warning).
bool parseLine(const string &line, const string &path, json &out,
               bool quiet = false) {
  try {
    out = json::parse(line);
    if (out.is_object() && out.contains("type") && out.at("type").is_string())
      return true;
  } catch (...) {
  }
  if (!quiet)
    cerr << "skink-agent: skipping a malformed task log line in " << path
        << endl;
  return false;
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
  removeFile(logPath(root, session));
}

json TaskLog::readHeaderFor(const string &root, const string &session) {
  auto p = logPath(root, session);
  if (!filesystem::exists(p))
    return json();
  ifstream in(p);
  string line;
  if (!getline(in, line) || line.empty())
    return json();
  // The header has no "type" field (it isn't an event), so this can't go
  // through parseLine's event-shaped check; a header that fails to parse
  // at all just means an unreadable log, same as a missing one.
  try {
    return json::parse(line);
  } catch (...) {
    return json();
  }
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
    if (parseLine(line, utf8Path(p), event, in.eof()))
      events.push_back(std::move(event));
  }
  return events;
}

size_t TaskLog::countEvents(const string &root, const string &session) {
  const auto p = logPath(root, session);
  ifstream in(p, ios::binary);
  string line;
  size_t count = 0;
  uintmax_t seen = 0;
  bool first = true;
  while (getline(in, line)) {
    seen += line.size() + !in.eof();
    json event;
    if (!line.empty() && !exchange(first, false) &&
        parseLine(line, utf8Path(p), event, in.eof()))
      ++count;
  }
  // A read that fails halfway ends like the file does.
  return seen == filesystem::file_size(p) ? count : 0;
}

string TaskLog::lastAnswer(const string &root, const string &session) {
  string answer;
  // Skink's own line isn't the result, unless there's no other.
  string line;
  for (const auto &event : readEventsFor(root, session)) {
    auto type = eventField<string>(event, "type", "");
    if (type == "turn_start") {
      answer.clear();
      line.clear();
    } else if (type == "text")
      answer += eventField<string>(event, "text", "");
    else if (type == "hand_back")
      line = eventField<string>(event, "text", "");
  }
  return utf8SafeTruncate(answer.empty() ? line : answer, 500);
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
  appendStore(path, dumpSafe(header) + "\n");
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
  receiptIds.clear();
  string openReceipt; // the controlId of the turn_start just seen, if any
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
    if (!parseLine(line, utf8Path(path), obj, in.eof()))
      continue;
    // A line can parse as a well-formed event (an object with a string
    // "type") and still carry a field of the wrong JSON type, or be
    // missing one this code expects (a hand-edited or partly-written
    // line): eventField never throws for that, giving back its fallback
    // instead, so one odd field can never make the rest of the log
    // unreadable.
    // a "seq" that isn't a JSON integer, or one that is but doesn't
    // fit in an int, is ignored outright, the same as if it weren't
    // there at all - never passed through get<int>(), which would
    // silently truncate a float or an out-of-range integer into
    // something that looks like a real sequence number but isn't one
    // this log ever wrote.
    if (obj.contains("seq") && obj.at("seq").is_number_integer()) {
      auto seq = obj.at("seq").get<int64_t>();
      if (seq >= numeric_limits<int>::min() && seq <= numeric_limits<int>::max())
        maxSeq = max(maxSeq, static_cast<int>(seq));
    }
    // Same single pass also builds the closed-receipt set hasReceipt
    // uses, instead of a second, separate scan later.
    const string type = eventField<string>(obj, "type", "");
    if (type == "turn_start")
      openReceipt = eventField<string>(obj, "controlId", "");
    else if (type == "turn_end") {
      // Only a genuinely completed receipt (stopReason end_turn) counts
      // as logged: closeInterruptedTurn's own turn_end("failed") for a
      // receipt torn by a crash between turn_start and the rest of its
      // atomic write must never mark that receipt as done - a retry with
      // the same controlId still needs to write the real answer. Read
      // before clearing, not the other way around: with a throwing
      // accessor, a non-string stopReason here used to skip the clear
      // below along with the receipt check, leaving a stale openReceipt
      // for whatever turn_end comes next; eventField can't throw, but
      // the order still shouldn't depend on that.
      string stopReason = eventField<string>(obj, "stopReason", "");
      if (!openReceipt.empty() && stopReason == "end_turn")
        receiptIds.insert(openReceipt);
      openReceipt.clear();
    }
  }
  require(!first);
  identifier = header.at("identifier").get<string>();
  sequence = maxSeq;
}

void TaskLog::append(json event) {
  appendAll({std::move(event)});
}

// One write for every event given: a crash between them (the OS writing
// only part of this one appendStore call) is the same torn-write case
// the newline guard already handles, but a multi-event receipt can never
// be split by two separate append() calls landing on either side of a
// concurrent reader's own read, the way receiptTurn relies on.
void TaskLog::appendAll(vector<json> events) {
  lock_guard lock(*guard);
  string lines;
  for (auto &event : events) {
    event["seq"] = ++sequence;
    event["at"] = now();
    lines += dumpSafe(event) + "\n";
  }
  appendStore(path, lines);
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

void TaskLog::turnStart(const string &question, bool handedBack, bool looked,
                        const string &provider, bool typed, optional<size_t> priorTurns) {
  flushText();
  json event = {{"type", "turn_start"}, {"question", question}};
  if (priorTurns)
    event["priorTurns"] = *priorTurns;
  if (handedBack)
    event["handedBack"] = true;
  if (!provider.empty())
    event["provider"] = provider;
  if (looked)
    event["looked"] = true;
  if (typed)
    event["typed"] = true;
  append(std::move(event));
}

void TaskLog::disclosure(bool recalled) {
  flushText();
  append({{"type", "disclosure"}, {"recalled", recalled}});
}

void TaskLog::toolCall(const string &toolCallId, const string &title,
                       const string &kind, const string &site) {
  flushText();
  // No rawInput here at all: a tool's typed-in form values, a password or
  // a tokened URL must never become part of this durable log. The live
  // tool_call update (built separately, in pages.cpp) still carries the
  // real argument; only the log, and so a later replay of it, never does.
  json event = {{"type", "tool_call"},
                {"toolCallId", toolCallId},
                {"title", utf8SafeTruncate(title, kMaxTitle)},
                {"kind", kind}};
  if (!site.empty())
    event["site"] = utf8SafeTruncate(site, kMaxTitle);
  append(std::move(event));
}

void TaskLog::toolStatus(const string &toolCallId, const string &status,
                         const json &passage, bool left, bool keptOpen) {
  flushText();
  json event = {
      {"type", "tool_status"}, {"toolCallId", toolCallId}, {"status", status}};
  if (!passage.is_null())
    event["passage"] = passage;
  if (left)
    event["left"] = true;
  if (keptOpen)
    event["keptOpen"] = true;
  append(std::move(event));
}

void TaskLog::handBack(const string &text, const string &asked, const string &tool,
                   const string &url, const string &site,
                   const string &page) {
  flushText();
  json event = {{"type", "hand_back"},
                {"text", text},
                {"asked", asked},
                {"tool", utf8SafeTruncate(tool, kMaxTitle)}};
  if (!url.empty())
    event["url"] = url;
  if (!site.empty())
    event["site"] = utf8SafeTruncate(site, kMaxTitle);
  if (!page.empty())
    event["page"] = utf8SafeTruncate(page, kMaxTitle);
  append(std::move(event));
}

void TaskLog::toolStep(const string &toolCallId, const string &text,
                       const string &status, bool uncertain, size_t step) {
  flushText();
  append({{"type", "tool_step"},
          {"toolCallId", toolCallId},
          {"text", text},
          {"step", step},
          {"uncertain", uncertain},
          {"status", status}});
}

void TaskLog::pageAction(const string &toolCallId, const string &line,
                         bool starting, size_t step) {
  flushText();
  append({{"type", starting ? "action_start" : "action_end"},
          {"toolCallId", toolCallId}, {"step", step}, {"text", line}});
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

void TaskLog::turnEnd(const string &stopReason, const string &tool,
                      bool openedRequest) {
  flushText();
  json event = {{"type", "turn_end"}, {"stopReason", stopReason}};
  if (!tool.empty())
    event["tool"] = tool;
  if (openedRequest)
    event["openedRequest"] = true;
  append(std::move(event));
}

void TaskLog::receiptTurn(const string &controlId, const string &question,
                          const string &answer) {
  flushText();
  // One write, not three separate append() calls: a reader can never see
  // this receipt half-logged (turn_start alone, with no text or turn_end
  // yet), which hasReceipt below relies on.
  appendAll({{{"type", "turn_start"},
             {"question", question},
             {"echo", false},
             {"controlId", controlId}},
            {{"type", "text"}, {"text", answer}},
            {{"type", "turn_end"}, {"stopReason", "end_turn"}}});
  receiptIds.insert(controlId);
}

bool TaskLog::hasReceipt(const string &controlId) const {
  return !controlId.empty() && receiptIds.contains(controlId);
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
    if (parseLine(line, utf8Path(path), event, in.eof()))
      events.push_back(std::move(event));
  }
  return events;
}
