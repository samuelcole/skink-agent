#pragma once
#include <filesystem>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Reads one field of an already-parsed log event, giving back "fallback"
// for a field that's missing, or present with the wrong JSON type,
// instead of throwing. A line that parsed as a well-formed event at all
// (an object with a string "type"; see tasks.cpp's parseLine) can still
// carry a field a hand-edited or partly-written line got wrong - a
// number where a string was expected, say - and every reader of an
// event past that point (TaskLog::open's own receipt scan,
// Session::replayTaskLocked, Session::idleTaskStatus,
// Session::closeInterruptedTurn) uses this one way to read a field, so
// none of them can be made to throw by it.
template <typename T>
T eventField(const nlohmann::json &event, const char *key, T fallback) {
  try {
    if (event.contains(key))
      return event.at(key).get<T>();
  } catch (...) {
  }
  return fallback;
}

// Reads one field a reader actually needs to act on correctly, giving
// back nullopt for a field that's missing or present with the wrong
// JSON type, rather than a fallback value a caller might mistake for
// real data. Unlike eventField, there's no safe default for these: a
// tool_status with no string "status", a turn_end with no string
// "stopReason", a permission_open/close with no string "requestId" or
// "toolCallId" - none of these have a value that means "treat this
// like it didn't say anything in particular". A caller gets an empty
// optional and skips the whole event, the same as if the line hadn't
// parsed at all. eventField's fallback stays reserved for fields whose
// wrong value is merely cosmetic (a tool's title or kind).
template <typename T>
std::optional<T> requiredField(const nlohmann::json &event, const char *key) {
  try {
    if (event.contains(key))
      return event.at(key).get<T>();
  } catch (...) {
  }
  return std::nullopt;
}

// The agent's own durable record of a task as it happens: what a person
// watching would see, mid-turn and across a restart, never page text,
// headers, recall resources or model-only nudges. Crash recovery uses the
// question and safe page-action lines for the model, not the whole log.
// One append-only JSON Lines file per session,
// STORE/tasks/<sessionId>.jsonl: a header line, then one JSON object per
// event, each carrying its own "seq" and "at".
//
// text() only buffers; every other call flushes that buffer first (and
// turnEnd() flushes it too), so streamed text is coalesced into one "text"
// event per run, never one per chunk. A dedicated mutex (not the session's
// approval lock) guards the buffer and every append, so a reader on another
// thread (a mid-turn session/load) can flush and read without ever waiting
// on a pending permission.
class TaskLog {
  using json = nlohmann::json;
  std::filesystem::path path;
  std::vector<json> textBuffer; // ordinary runs and separate handoff chunks
  int sequence = 0;
  std::unique_ptr<std::mutex> guard = std::make_unique<std::mutex>();
  // Every closed receipt's controlId, built with one scan at open() (and
  // kept up to date by receiptTurn itself), so hasReceipt is a lookup,
  // never a fresh whole-log scan per shortcut or per imported item.
  std::set<std::string> receiptIds;
  void append(json event);
  // One write for every event given, each still getting its own seq/at:
  // used where more than one event must never be split across two
  // separate appendStore calls (see receiptTurn).
  void appendAll(std::vector<json> events);

public:
  std::string identifier;

  static std::string mintIdentifier(); // RFC 9562 UUIDv7, lowercase
  static std::filesystem::path logPath(const std::string &root,
                                       const std::string &session);
  static void erase(const std::string &root, const std::string &session);
  // Header (or a null json if the log doesn't exist) and the events after
  // it, in file order. Static so session/list can report on a session with
  // no live, open TaskLog instance.
  static json readHeaderFor(const std::string &root, const std::string &session);
  static std::vector<json> readEventsFor(const std::string &root,
                                         const std::string &session);

  // The last turn's short passage and optional sign-in failure for the list.
  static std::pair<std::string, json> lastResult(const std::string &root,
                                                 const std::string &session);

  bool isOpen() const { return !path.empty(); }
  // Starts a brand-new log with its header. The file must not already exist.
  void create(const std::string &root, const std::string &session,
             const std::string &providerId, const std::string &modelId);
  // Opens an existing log for further appends, continuing its sequence.
  void open(const std::string &root, const std::string &session);

  // handedBack: the person pressed a button, so question is only for the model
  // and the log. The window is never sent it.
  // looked: they pressed it on a page, with no question at all.
  // provider: the AI it goes to, as Provider::who() says. Empty if none.
  // typed: the browser said that the person typed the question.
  // memory: if it's to be remembered, its "id" for the memory service and when
  // it came, "at": see unsaved().
  void turnStart(const std::string &question, bool handedBack = false,
                 bool looked = false, const std::string &provider = "",
                 bool typed = false, std::optional<size_t> priorTurns = {},
                 bool retry = false, const json &memory = nullptr,
                 bool expectSent = false);
  // What the person typed that memory isn't known to be finished with, in every
  // task's log. Skink may have closed first.
  struct Unsaved {
    std::string session, text, id, at;
    std::string provider; // the AI it went to, as Provider::who() says
  };
  static std::vector<Unsaved> unsaved(const std::string &root);
  // Memory is finished with this message: it's saved, or given up. On any
  // thread, and the task needn't be open. Never makes a log.
  static void memoryDone(const std::string &root, const std::string &session,
                         const std::string &id);
  // That AI has the words now. For a turn that had to wait, and so started
  // without saying its provider, and for what's to be remembered.
  void sentTo(const std::string &provider, const json &ai = nullptr);
  void otariAttempt(const std::string &id);
  void otariLesson(bool pending) {
    append({{"type", pending ? "otari_lesson_pending" : "otari_lesson_done"}});
  }
  void otariResult(const std::string &id, const std::string &provider,
                   const char *hosted, bool singleAttempt);
  static void otariMemory(const std::string &root, const std::string &session,
                          json facts);
  void disclosure(bool recalled);
  void text(const std::string &chunk, const std::string &needsEyes = {});
  void flushText();
  // The person closed the task's last page. Words still being written stay
  // where they are: if this can't be saved, they aren't lost with it.
  void pageClosed() { append({{"type", "page_closed"}}); }
  // title is capped at 256 bytes (never splitting a UTF-8 code point).
  // No rawInput is logged at all: see the .cpp for why. A live tool_call
  // keeps the original, full title and its rawInput; only what's written
  // here, and so what a later replay shows, is capped or omitted.
  // site is the host a step opens, never its full address.
  void toolCall(const std::string &toolCallId, const std::string &title,
               const std::string &kind, const std::string &site = "");
  // passage: already sanitized by the caller (see tools/passage.h); null
  // (the default) logs no "passage" field at all.
  // left: it wasn't done because the person was using the page.
  void toolStatus(const std::string &toolCallId, const std::string &status,
                  const nlohmann::json &passage = nlohmann::json(),
                  bool left = false, bool keptOpen = false,
                  bool pageChanged = false, bool openedCheck = false);
  // One of the things a call did, such as a click. text names what it was
  // done to, never what was typed.
  void toolStep(const std::string &toolCallId, const std::string &text,
                const std::string &status, bool uncertain, size_t step);
  // Model-only dispatch and outcome, never the arguments or the page's reply.
  void pageAction(const std::string &toolCallId, const std::string &line,
                  bool starting, size_t step);
  // The end of an answer that left a step to the person, and what is taken up
  // again when they hand the page back: the tool, and the address of a page
  // that was to be opened, if it holds no secret. Nothing else the call was
  // given is kept but its site: see toolCall.
  void handBack(const std::string &text, const std::string &asked,
            const std::string &tool, const std::string &url,
            const std::string &site,
                const std::string &page = "");
  void permissionOpen(const std::string &requestId,
                      const std::string &toolCallId);
  void permissionClose(const std::string &requestId,
                       const std::string &outcome);
  // tool: the sanitized name of the tool that failed the turn, if known.
  // A failed request may already have opened the address in its question.
  // Keep that fact, never another copy of the address or tool arguments.
  // notRemembered: what turnStart() said is to be remembered won't be.
  void turnEnd(const std::string &stopReason, const std::string &tool = "",
               bool openedRequest = false, const std::string &company = "",
               const std::string &reason = "", bool notRemembered = false,
               bool otariUncertain = false, bool noAISend = false);
  // A shortcut or offline-import receipt: a real thing that happened,
  // logged the same shape run() logs a turn, but never echoed live and
  // tagged with controlId so a later load can tell whether this exact
  // receipt is already in the log (hasReceipt), independent of whatever
  // chats.json separately knows.
  void receiptTurn(const std::string &controlId, const std::string &question,
                   const std::string &answer);
  bool hasReceipt(const std::string &controlId) const;

  // Every event after the header, in file order (thread-safe with the
  // writers above, via the same per-log mutex). A line that fails to
  // parse is skipped (and counted to stderr), not thrown: one torn or
  // corrupt line must never make the rest of a log, or another session's
  // own log, unreadable. Strict readers instead refuse malformed, truncated
  // or missing event lines rather than treating the remaining log as proof.
  std::vector<json> readEvents(bool strict = false, bool includeDetachedOtari = false) const;
};
