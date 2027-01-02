#include "tasks.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <regex>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMaxTitle = 256; // bytes, not characters

// One append at a time, to any log: memoryDone() has no TaskLog to share a lock
// with, and Windows refuses a second writer.
mutex appending;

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

// Goes over a log's events, the same way for everyone who reads them: in
// binary, or Windows would end some lines, or the file, elsewhere. header gets
// the first line.
void scan(const filesystem::path &path, const function<void(json &)> &each,
          string *header = nullptr, bool strict = false,
          bool includeDetachedOtari = false) {
  ifstream in(path, ios::binary);
  if (strict)
    require(in.is_open());
  const auto name = utf8Path(path);
  bool first = true;
  int64_t seq = 0;
  for (string line; getline(in, line);) {
    if (strict)
      require(!in.eof() && !line.empty() && line != "\r");
    if (line.empty() || line == "\r")
      continue;
    if (exchange(first, false)) {
      if (header)
        *header = line;
      continue;
    }
    json event;
    const bool parsed = parseLine(line, name, event, in.eof());
    if (strict) {
      // The memory service appends settlement outside the open TaskLog's
      // event sequence. It never establishes that a turn reached an AI.
      require(parsed);
      if (event.at("type") == "memory_done") {
        require(event.size() == 3 && !eventField<string>(event, "id", "").empty() &&
                !eventField<string>(event, "at", "").empty());
        continue;
      }
      if (!event.contains("seq") && (event.at("type") == "otari_memory_attempt" ||
          event.at("type") == "otari_memory_result" || event.at("type") == "otari_memory_done")) {
        if (includeDetachedOtari) each(event);
        continue;
      }
      require(eventField<int64_t>(event, "seq", 0) == ++seq &&
              event.at("seq").is_number_integer());
    }
    if (parsed)
      each(event);
  }
  if (strict)
    require(!first && in.eof() && !in.bad());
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
  ifstream in(p, ios::binary);
  string line;
  while (getline(in, line) && (line.empty() || line == "\r")) // as scan() does
    ;
  // The header has no "type" field (it isn't an event), so this can't go
  // through parseLine's event-shaped check; a header that fails to parse
  // at all just means an unreadable log, same as a missing one.
  try {
    auto header = json::parse(line);
    header.at("identifier").get<string>(); // as open() needs it
    return header;
  } catch (...) {
    return json();
  }
}

vector<json> TaskLog::readEventsFor(const string &root,
                                    const string &session) {
  vector<json> events;
  const auto p = logPath(root, session);
  if (filesystem::exists(p))
    scan(p, [&](json &event) { events.push_back(std::move(event)); });
  return events;
}

// Never copy route data or an arbitrary object from disk into the list.
static json signInStop(const string &reason, const string &company) {
  if ((company == "ChatGPT" || company == "Otari") &&
      (reason == "signed_out" || reason == "key_refused" ||
       reason == "sign_in_changed"))
    return {{"reason", reason}, {"provider", company}};
  return nullptr;
}

pair<string, json> TaskLog::lastResult(const string &root, const string &session) {
  string answer;
  json signIn;
  // Skink's own line isn't the result, unless there's no other.
  string line;
  for (const auto &event : readEventsFor(root, session)) {
    auto type = eventField<string>(event, "type", "");
    if (type == "turn_start") {
      answer.clear();
      line.clear();
      signIn = nullptr;
    } else if (type == "turn_end") {
      const auto saved = eventField<json>(event, "signIn", nullptr);
      signIn = signInStop(eventField<string>(saved, "reason", ""),
                          eventField<string>(saved, "provider", ""));
    } else if (type == "text")
      answer += eventField<string>(event, "text", "");
    else if (type == "hand_back")
      line = eventField<string>(event, "text", "");
  }
  return {utf8SafeTruncate(answer.empty() ? line : answer, 500), signIn};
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
  int maxSeq = 0;
  string header;
  receiptIds.clear();
  string openReceipt; // the controlId of the turn_start just seen, if any
  scan(path, [&](json &obj) {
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
  }, &header);
  // The header itself must be readable: without it there is no identifier or
  // provenance to open this log as.
  identifier = json::parse(header).at("identifier").get<string>();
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
  lock_guard one(appending);
  appendStore(path, lines, false); // a new one would have no header
}

void TaskLog::text(const string &chunk, const string &needsEyes) {
  if (chunk.empty())
    return;
  lock_guard lock(*guard);
  // Keep the request separate without making live delivery wait for disk.
  if (!needsEyes.empty())
    textBuffer.push_back({{"type", "text"}, {"text", chunk}, {"needsEyes", needsEyes}});
  else if (textBuffer.empty() || textBuffer.back().contains("needsEyes"))
    textBuffer.push_back({{"type", "text"}, {"text", chunk}});
  else
    textBuffer.back().at("text").get_ref<string &>() += chunk;
}

void TaskLog::flushText() {
  vector<json> pending;
  {
    lock_guard lock(*guard);
    pending.swap(textBuffer);
  }
  auto next = pending.begin();
  try {
    // One at a time, so that a retry never writes again what is already there.
    for (; next != pending.end(); ++next)
      append(*next);
  } catch (...) {
    // Kept for the next try, or the turn could close without its answer.
    lock_guard lock(*guard);
    textBuffer.insert(textBuffer.begin(), next, pending.end());
    throw;
  }
}

void TaskLog::turnStart(const string &question, bool handedBack, bool looked,
                        const string &provider, bool typed, optional<size_t> priorTurns,
                        bool retry, const json &memory, bool expectSent) {
  flushText();
  json event = {{"type", "turn_start"}, {"question", question}};
  if (expectSent)
    event["expectSent"] = true;
  if (priorTurns)
    event["priorTurns"] = *priorTurns;
  if (retry)
    event["retry"] = true;
  if (handedBack)
    event["handedBack"] = true;
  if (!provider.empty())
    event["provider"] = provider;
  if (looked)
    event["looked"] = true;
  if (typed)
    event["typed"] = true;
  if (!memory.is_null())
    event["memory"] = memory;
  append(std::move(event));
}

vector<TaskLog::Unsaved> TaskLog::unsaved(const string &root) {
  static const regex id("[0-9a-f]{32}"),
      at("[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3}Z");
  vector<Unsaved> all;
  error_code none;
  for (filesystem::directory_iterator files(nativePath(root) / "tasks", none), end;
       !none && files != end; files.increment(none)) {
    const auto &path = files->path();
    if (path.extension() != ".jsonl")
      continue;
    vector<Unsaved> found;
    try {
      const auto session = utf8Path(path.stem());
      logPath(root, session); // or nothing could ever be noted there
      bool open = false; // found's last is of the turn being read
      ifstream in(path, ios::binary);
      for (string line; getline(in, line);) {
        // Most of a log is answers. Only what can matter here is parsed.
        if (line.find("\"memory") == string::npos &&
            line.find("\"turn_start\"") == string::npos &&
            line.find("\"sent\"") == string::npos)
          continue;
        const json event = json::parse(line, nullptr, false);
        if (!event.is_object())
          continue;
        const auto type = eventField<string>(event, "type", "");
        if (type == "turn_start") {
          const auto note = eventField<json>(event, "memory", nullptr);
          Unsaved one{session, eventField<string>(event, "question", ""),
                      eventField<string>(note, "id", ""),
                      eventField<string>(note, "at", ""), ""};
          open = !one.text.empty() && regex_match(one.id, id) && regex_match(one.at, at);
          if (open)
            found.push_back(std::move(one));
        } else if (type == "sent" && open) {
          found.back().provider = eventField<string>(event, "provider", "");
        } else if (type == "turn_end" && open) {
          if (!eventField<bool>(event, "memory", true))
            found.pop_back();
          open = false;
        } else if (type == "memory_done") {
          const auto done = eventField<string>(event, "id", "");
          // The turn can still be open: a newer one may have saved its words.
          if (open && found.back().id == done)
            open = false;
          erase_if(found, [&](const auto &one) { return one.id == done; });
        }
      }
    } catch (...) {
      // A log that can't be read keeps nobody else's message from being saved.
    }
    // One that never reached its AI isn't sent to it now. turn_start only says
    // which AI it was meant for.
    for (auto &one : found)
      if (!one.provider.empty())
        all.push_back(std::move(one));
  }
  ranges::stable_sort(all, {}, &Unsaved::at);
  return all;
}

void TaskLog::memoryDone(const string &root, const string &session,
                         const string &id) {
  // Without a "seq": those are the open TaskLog's to give.
  const json event = {{"type", "memory_done"}, {"id", id}, {"at", now()}};
  const auto path = logPath(root, session);
  lock_guard one(appending);
  if (filesystem::exists(path)) // the task may be deleted
    appendStore(path, dumpSafe(event) + "\n", false);
}

void TaskLog::otariMemory(const string &root, const string &session, json facts) {
  // The memory comparison can run after its turn is closed, or after the
  // session is unloaded. Only the open TaskLog can assign sequence numbers.
  const auto path = logPath(root, session);
  facts["at"] = now();
  lock_guard one(appending);
  if (filesystem::exists(path))
    appendStore(path, dumpSafe(facts) + "\n", false);
}

void TaskLog::sentTo(const string &provider, const json &ai) {
  flushText();
  json event = {{"type", "sent"}, {"provider", provider}};
  if (ai.is_object())
    event["ai"] = ai;
  append(std::move(event));
}

void TaskLog::otariAttempt(const string &id) {
  append({{"type", "otari_attempt"}, {"id", id}});
}

void TaskLog::otariResult(const string &id, const string &provider,
                          const char *hosted, bool singleAttempt) {
  json event{{"type", "otari_result"}, {"id", id}, {"hosted", hosted},
             {"singleAttempt", singleAttempt}};
  if (!provider.empty())
    event["provider"] = provider;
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
                         const json &passage, bool left, bool keptOpen,
                         bool pageChanged, bool openedCheck) {
  flushText();
  json event = {
      {"type", "tool_status"}, {"toolCallId", toolCallId}, {"status", status}};
  if (!passage.is_null())
    event["passage"] = passage;
  if (left)
    event["left"] = true;
  if (keptOpen)
    event["keptOpen"] = true;
  if (pageChanged)
    event["pageChanged"] = true;
  else if (openedCheck)
    event["openedCheck"] = true;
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
                      bool openedRequest, const string &company,
                      const string &reason, bool notRemembered, bool otariUncertain,
                      bool noAISend) {
  flushText();
  json event = {{"type", "turn_end"}, {"stopReason", stopReason}};
  if (!tool.empty())
    event["tool"] = tool;
  if (openedRequest)
    event["openedRequest"] = true;
  if (notRemembered)
    event["memory"] = false;
  if (otariUncertain)
    event["otariUncertain"] = true;
  if (noAISend)
    event["noAISend"] = true;
  if (auto signIn = signInStop(reason, company); !signIn.is_null())
    event["signIn"] = std::move(signIn);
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

vector<json> TaskLog::readEvents(bool strict, bool includeDetachedOtari) const {
  lock_guard lock(*guard);
  vector<json> events;
  if (!path.empty() && filesystem::exists(path))
    scan(path, [&](json &event) { events.push_back(std::move(event)); }, nullptr, strict,
         includeDetachedOtari);
  return events;
}
