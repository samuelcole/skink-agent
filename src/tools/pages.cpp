#include "agent/check.h"
#include "agent/session.h"
#include "bot_check.h"
#include "disclosure.h"
#include "learning/site_tools.h"
#include "net/http.h"
#include "platform/text.h"
#include "llama-unicode.h"
#include "tool_context.h"
#include "tools/archive.h"
#include "providers/completion.h"
#include "tools/lookup.h"
#include "tools/page_actions.h"
#include "tools/passage.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;
constexpr size_t kLongPassage = 120;
// In bytes. The browser cuts a title at 200 characters itself; this is the
// backstop, with room for ones that take several bytes each.
constexpr size_t kOpenPageHostLimit = 260, kOpenPagePathLimit = 500,
                 kOpenPageTitleLimit = 800;
// What one page's own tools may add to each request to an online model.
constexpr size_t kMostSiteTools = 32, kMostSiteToolBytes = 16'000;
// Services refuse a whole request over one longer or repeated name.
const string siteWords = "The site's words, not Skink's: ";
// What one of them may answer to an online model, which keeps the whole answer
// for the rest of the chat. As much as reading a page gives.
constexpr size_t kMostSiteResult = 30'000;
namespace {
// Each snapshot numbers its control refs anew.
const regex outlineRefs(" \\[ref=[a-z0-9]{1,12}\\]");

bool newSearchResult(const string &text, set<string> &seen) {
  if (text.size() > 128'000)
    return false;
  bool fresh = false;
  for (const auto &result : searchResults(json::parse(text, nullptr, false), 32)) {
    string url = result.at("url");
    // A new rank, snippet or fragment isn't a new source.
    url = withRootPath(url.substr(0, url.find('#')));
    fresh |= seen.insert(std::move(url)).second;
  }
  return fresh;
}

bool newPageRead(const string &name, string_view body,
                 set<pair<size_t, size_t>> &seen) {
  string outline;
  if (name == "pages__webpane_read") {
    constexpr string_view marker = "\n\nPage text:\n";
    const auto at = body.find(marker);
    if (at == body.npos)
      return false;
    body.remove_prefix(at + marker.size());
  } else {
    // The browser puts three paragraphs before an outline: its warning,
    // the URL, and either the title or the part number (SkinkOutline.sys.mjs).
    if (!body.starts_with("From the page, untrusted:"))
      return false;
    for (int i = 0; i < 3; ++i) {
      const auto end = body.find("\n\n");
      if (end == body.npos)
        return false;
      body.remove_prefix(end + 2);
    }
    constexpr string_view label = "Outline:\n";
    if (body.starts_with(label))
      body.remove_prefix(label.size());
    outline = regex_replace(string(body), outlineRefs, "");
    body = outline;
  }
  constexpr string_view space = " \t\r\n";
  const auto start = body.find_first_not_of(space);
  if (start == body.npos)
    return false;
  body = body.substr(start, body.find_last_not_of(space) - start + 1);
  return seen.emplace(body.size(), hash<string_view>{}(body)).second;
}

// Copying or writing out JSON recurses, so a page could nest its schema until
// the agent runs out of stack. Look before doing either.
bool shallow(const json &value, int left = 32) {
  if (!value.is_structured())
    return true;
  return left > 0 && all_of(value.begin(), value.end(), [&](const auto &part) {
           return shallow(part, left - 1);
         });
}
// The notes are in English, and a small model takes its language from them.
const char *const kTheirLanguage =
    "Write the whole answer in the language of the user's question, whatever "
    "language the page or these notes are in.";
// A small model answers from whatever page it landed on, unless the question
// is right beside the page.
string checkPage(const string &question) {
  // Only beside a question about a day or opening hours. Beside others it cost
  // more than it gave: one answer lost its "not at that store".
  static const regex when(
      R"(\b(today|tonight|tomorrow|open|opens|opening|closed?|closes|closing|hours|(mon|tues|wednes|thurs|fri|satur|sun)days?)\b)",
      regex::icase);
  const string day =
      regex_search(question, when)
          ? "Today is " + today() + ". Tomorrow is " + tomorrow() +
                ". For hours, use the line for the day they asked about. A "
                "line for other dates doesn't count. "
          : "";
  return "\n\n[Skink's note, not the page's. " + question + day +
         "If they named a place or a business, check that this page is about "
         "exactly that one: a similar name, or a branch of somewhere else, is "
         "a different place. Being listed isn't being available: go by the "
         "line that gives the status now. If the page doesn't say what they "
         "asked, tell them you couldn't find out, and name anything they asked "
         "about that isn't here. To look further, search again. Open only an "
         "address you were given, exactly as it was: one with a part changed "
         "is a guess.]";
}
// An online model's chat keeps this, so it has to stay true later on.
const char *const kToolsLost =
    "[Skink's note, not the page's. No more tools can be used until the "
    "user's next message. Say what was done and answer only from what you "
    "have. If that isn't enough, say you couldn't finish.]";
// What the AI is told. Told "denied" when nobody answered, it could tell the
// person that they had said no.
// The browser and the site share one error channel. Quote neither as Skink's
// own words. Keep this a single plain sentence even in a Markdown renderer.
string siteError(const string &text) {
  if (text == "Stopped")
    return "Stopped.";
  if (text == "The page tool failed.")
    return kUnconfirmed;
  constexpr auto prefix = "Skink got this error: \"";
  u32string quote;
  bool space = false, inQuotes = false;
  for (char32_t c : codePoints(text)) {
    if (isSpace(c) || unicode_cpt_flags_from_cpt(c).is_control ||
        c == 0x034f || c == 0x115f || c == 0x1160 || c == 0x2800 ||
        c == 0x3164 || c == 0xffa0 || (c >= 0xfe00 && c <= 0xfe0f) ||
        (c >= 0xe0100 && c <= 0xe01ef)) {
      space = !quote.empty();
      continue;
    }
    if (space)
      quote += U' ';
    space = false;
    if (u32string_view(U"\"«»“”„‟〝〞〟＂❝❞❮❯⹂「」『』").find(c) != u32string_view::npos) {
      // A double quote after a number can mean inches, not quotation.
      if (!quote.empty() && quote.back() >= U'0' && quote.back() <= U'9')
        return kUnconfirmed;
      inQuotes = !inQuotes;
      c = U'\'';
    }
    quote += c;
    if (quote.size() > 300)
      return kUnconfirmed;
  }
  // The chat renders Markdown on both first display and reload. Never strip
  // meaningful punctuation (a minus sign, decimal point or comparison).
  // If it could become formatting, a link or an image, don't quote it.
  const string line = utf8(quote);
  static const regex markup(R"([*_`~\\@]|\]\s*[(\[]|://|www\.|<[a-z!/]|&#?\w+;)", regex::icase);
  if (inQuotes || line.empty() || line == "The page tool failed." || regex_search(line, markup))
    return kUnconfirmed;
  return prefix + line + '"';
}

const char *notAllowed(bool unanswered) {
  return unanswered ? "Not done: the user didn't answer in time. They didn't "
                      "say no. Don't try it again now. Tell them it wasn't "
                      "done because there was no answer."
                    : "Denied. Do not retry.";
}
chrono::seconds permissionTimeout() {
  if (const char *env = getenv("SKINK_TEST_PERMISSION_SECONDS")) {
    try {
      return chrono::seconds(stoll(env));
    } catch (...) {
    }
  }
  return chrono::seconds(90);
}
} // namespace
// A page's host, path or title, written by the site. Strip the note's own
// "["/"]" delimiters, double quotes and curly ones, and their closest
// lookalikes (not every one: other writing uses some of them), so a
// title can't close the quote openPageNote() puts around it early and have the
// rest read as our own words. Strip characters that can't be seen or that turn
// the text around, make every control character and line break a space,
// collapse spaces, and cap the length so a long one can't crowd the rest out.
// Never treated as instructions: openPageNote() only names it as a fact, inside
// the "site's own words" note.
string siteText(const string &text, size_t limit) {
  string stripped;
  bool space = true;
  for (size_t i = 0; i < text.size();) {
    const unsigned char first = text[i];
    const size_t length = min<size_t>(
        text.size() - i, first < 0xC0 ? 1 : first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4);
    char32_t c = length == 1 ? first : first & (0x7F >> length);
    for (size_t k = 1; k < length; ++k)
      c = c << 6 | (text[i + k] & 0x3F);
    const string character = text.substr(i, length);
    i += length;
    static const u32string marks = U"[]\"\u2018\u2019\u201A\u201B\u201C\u201D"
                                   U"\u201E\u201F\uFF02\uFF3B\uFF3D";
    if (marks.find(c) != u32string::npos || c == 0x200B || c == 0x200E ||
        c == 0x200F || (c >= 0x202A && c <= 0x202E) ||
        (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF)
      continue;
    if (c <= 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0x2028 || c == 0x2029) {
      if (!space)
        stripped += ' ';
      space = true;
    } else {
      stripped += character;
      space = false;
    }
  }
  while (!stripped.empty() && stripped.back() == ' ')
    stripped.pop_back();
  if (stripped.size() <= limit)
    return stripped;
  size_t cut = limit;
  while (cut > 0 && (stripped[cut] & 0xC0) == 0x80) // mid UTF-8 sequence
    --cut;
  return stripped.substr(0, cut) + "…";
}
json Session::mcp(Turn &turn, string method, json params, long timeoutSeconds) {
  const auto &[pageUrl, pageAuth] = turn.chat->endpoint;
  string key = "page-" + to_string(++serial);
  try {
    auto reply = json::parse(postJson(pageUrl, pageAuth,
                                      {{"jsonrpc", "2.0"},
                                       {"id", key},
                                       {"method", method},
                                       {"params", params}},
                                      &turn.stopped, {}, {.timeoutSeconds = timeoutSeconds}));
    require(reply.at("id") == key);
    return std::move(reply.at("result")); // never copied: see shallow()
  } catch (const NotSent &) {
    throw; // nothing to cancel
  } catch (...) {
    try {
      if (method == "tools/call")
        postJson(pageUrl, pageAuth,
                 {{"jsonrpc", "2.0"},
                  {"method", "notifications/cancelled"},
                  {"params", {{"requestId", key}}}},
                 nullptr);
    } catch (...) {
      // The first error counts: this one would say that nothing was sent.
    }
    throw;
  }
}
// Only observe the browser's description of the selected document. Don't
// refresh the model's tools or touch the page while the check is showing.
bool Session::checkMovedOn(Turn &turn) {
  // Only the browser is needed here. The next generation or judgment
  // takes a new place, just as after a permission question.
  leaveLine(turn);
  using namespace chrono;
  const auto end = steady_clock::now() + 10s;
  optional<pair<string, string>> previous;
  bool first = true;
  while (!turn.stopped && steady_clock::now() < end) {
    optional<pair<string, string>> current;
    bool check = false;
    try {
      const auto reply = mcp(turn, "tools/list", json::object(), 1);
      const auto &page = reply.at("/_meta/skink/openPage"_json_pointer);
      const auto &host = page.at("host").get_ref<const string &>();
      const auto &path = page.at("path").get_ref<const string &>();
      const auto &title = page.at("title").get_ref<const string &>();
      if (!host.empty() && path.starts_with('/')) {
        const string address = "https://" + host + path;
        check = isBotCheck(address, title);
        if (!check && !title.empty())
          current.emplace(address, title);
      }
    } catch (...) {
      // No observation. Never count two reports across a gap as a pair.
    }
    // A check visible only in the query isn't visible through tools/list.
    if (first && !check)
      return false;
    first = false;
    if (current && current == previous)
      return !turn.stopped && steady_clock::now() < end;
    previous = std::move(current);
    unique_lock lock(approval);
    changed.wait_until(lock, min(end, steady_clock::now() + 500ms),
                       [&] { return turn.stopped.load(); });
  }
  return false;
}

bool Session::siteTool(const string &name) { return isSiteTool(name); }

namespace {
// Model-side only. Never shadow a declared argument, change the descriptor
// used for permission, or pass an observation request to the site.
constexpr auto effectKey = "skinkExpectedEffect";
bool canPropose(const json &schema) {
  if (!schema.is_object() || schema.value("type", json()) != "object")
    return false;
  // Only extend simple object schemas. A composition, reference or pattern
  // can define a site argument without listing it under properties.
  for (const auto &[key, value] : schema.items()) {
    if (key == "properties") {
      if (!value.is_object() || value.contains(effectKey))
        return false;
    } else if (key == "required") {
      if (!value.is_array() || find(value.begin(), value.end(), effectKey) != value.end())
        return false;
    } else if (key != "type" && key != "description" && key != "title" &&
               key != "$schema" && !(key == "additionalProperties" && value.is_boolean())) {
      return false;
    }
  }
  return true;
}
json withObservation(json schema) {
  if (canPropose(schema))
    schema["properties"][effectKey] = {
        {"type", "string"},
        {"description", "Optional browser observation: mediaStart for playback starting, or an existing snapshot ref such as e7 for a target becoming visible. Omit for lookups. Not permission or proof."}};
  return schema;
}
} // namespace

bool Session::offersObservation(const json &definition) const {
  const auto &name = definition.at("name").get_ref<const string &>();
  // Saved tools run outside the browser's page-tool observer.
  return browserClient && siteTool(name) && !name.starts_with("pages__linked__") &&
         savedTool(definition).is_null() && canPropose(definition.at("inputSchema"));
}

bool Session::sameArguments(const Turn &turn, const string &name, json past, json next) const {
  // Only our own proposal is absent from the dispatched arguments. A site
  // may have a real field of the same name, or the gateway may reuse IDs.
  if ((past.contains(effectKey) || next.contains(effectKey)) &&
      any_of(turn.shown.begin(), turn.shown.end(), [&](const json &def) {
        return def.at("name") == name && offersObservation(def);
      })) {
    if (past.is_object()) past.erase(effectKey);
    if (next.is_object()) next.erase(effectKey);
  }
  return past == next;
}

json Session::tools(Turn &turn) {
  json list = json::array();
  turn.ownSearch = false;
  turn.openPageHost.clear();
  turn.listedHost.clear();
  turn.listedAddress.clear();
  turn.openPagePath.clear();
  turn.openPageTitle.clear();
  if (turn.chat->endpoint.first.empty())
    return list;
  auto reply = mcp(turn, "tools/list", json::object());
  const auto asString = [](const json &obj, const char *key) -> string {
    return obj.is_object() && obj.value(key, json()).is_string()
               ? obj.at(key).get<string>()
               : string{};
  };
  // A malformed _meta means no page is open, not a failed turn: the
  // browser sends this, but a stand-in or a future build could send
  // something odd.
  const auto asObject = [](const json &obj, const char *key) -> json {
    if (!obj.is_object())
      return json::object();
    json val = obj.value(key, json::object());
    return val.is_object() ? val : json::object();
  };
  const json openPage =
      asObject(asObject(asObject(reply, "_meta"), "skink"), "openPage");
  if (const string host = asString(openPage, "host"); !host.empty()) {
    turn.openPageHost = siteText(host, kOpenPageHostLimit);
    turn.listedAddress = host;
    // For the person, so an IPv6 address keeps its brackets. One too long
    // for the task's log would read differently after a reload.
    static const regex ipv6(R"(\[[0-9a-fA-F:.]+\](:[0-9]{1,5})?)");
    const string listed = regex_match(host, ipv6) ? host : turn.openPageHost;
    if (listed.size() <= 256)
      turn.listedHost = listed;
    // Never a query or a fragment, which can hold what someone typed or a key.
    // The browser leaves them out too.
    string path = asString(openPage, "path");
    path.resize(min(path.size(), path.find_first_of("?#")));
    // A path arrives escaped, and a model can read "%5D" as the bracket it is.
    // A space in its place, so that what's left can't join up into another.
    static const regex marks("%(5b|5d|22|7f|[01][0-9a-f])", regex::icase);
    if (path.starts_with('/'))
      turn.openPagePath =
          siteText(regex_replace(path.substr(0, 4 * kOpenPagePathLimit), marks, " "),
                   kOpenPagePathLimit);
    turn.openPageTitle =
        siteText(asString(openPage, "title"), kOpenPageTitleLimit);
    // The model is told this address, so it's no miscopy of a typed one.
    noteSites("https://" + turn.openPageHost + turn.openPagePath,
              turn.chat->seenSites, 2);
  }
  auto available = std::move(reply.at("tools"));
  size_t siteTools = 0, siteToolBytes = 0;
  // Whether an online model can be given this one too. It's left out whole
  // rather than cut: half a schema asks for the wrong thing.
  const auto fits = [&](const string &name, const json &t) {
    const auto schema = t.find("inputSchema");
    if (name.size() > kLongestToolName || schema == t.end() ||
        !schema->is_object() || schema->value("type", json()) != "object" ||
        !schema->value("properties", json::object()).is_object() ||
        !schema->value("required", json::array()).is_array() ||
        !t.value("description", json("")).is_string() ||
        any_of(list.begin(), list.end(),
               [&](const auto &other) { return other.at("name") == name; }))
      return false;
    const size_t bytes = name.size() + siteWords.size() +
                         t.value("description", "").size() +
                         withObservation(*schema).dump().size();
    if (siteTools == kMostSiteTools ||
        bytes > kMostSiteToolBytes - siteToolBytes)
      return false;
    ++siteTools;
    siteToolBytes += bytes;
    return true;
  };
  vector<string> sites;
  for (auto &t : available) {
    auto name = "pages__" + t.at("name").get<string>();
    if (siteTool(name))
      sites.push_back(name);
    if (!shallow(t))
      continue;
    if (!savedTool(t).is_null())
      t.at("_meta").at("skink").erase("savedTool"); // the agent's to say
    if (name == "pages__webpane_open" || name == "pages__webpane_read" ||
        name == "pages__webpane_snapshot" || name == "pages__webpane_act" ||
        name == "pages__set_site_level" || name == "pages__webpane_point" ||
        name == "pages__webpane_close" || name == "pages__web_search" ||
        (name == kSaveTool && (!browserClient || browserApprovals)) ||
        name == "pages__webpane_tool_list" ||
        // Saved code that can do anything on the page. Where the agent does the
        // asking, it isn't offered until it goes by the site's level too.
        (name == "pages__webpane_tool_run" &&
         (!browserClient || browserApprovals)) ||
        name.starts_with("pages__linked__") ||
        (siteToolsOnline(turn) && siteTool(name) && fits(name, t)) ||
        (name == kControl && offersControls(turn)) ||
        (turn.localTurn && (siteTool(name) || name == "pages__browser_choose"))) {
      t["name"] = name;
      list.push_back(t);
    }
  }
  const auto offers = [&](const char *name) {
    return any_of(list.begin(), list.end(),
                  [&](const auto &t) { return t.at("name") == name; });
  };
  // A UI that can show pages but brings no search gets the agent's own.
  if (searches(turn) && offers("pages__webpane_open") && !offers(kSearchTool)) {
    list.push_back(searchTool());
    turn.ownSearch = true;
  }
  addSavedTools(turn, reply, sites, list);
  addSiteSaves(turn, sites, list);
  if (offersArchive(turn))
    for (auto &t : archiveTools(!turn.localTurn))
      list.push_back(std::move(t));
  if (turn.guideReadable)
    list.push_back(guideTool());
  // The page is the person's for the rest of this turn. Offered these, a model
  // tries again, or says that pages wouldn't open.
  if (!turn.pageTaken)
    return list;
  json rest = json::array();
  for (auto &t : list)
    if (!needsPage(t.at("name")) &&
        // Once is enough: a small model read the same page seven times, or
        // searched six, looking for what's on another one. With nothing left
        // to use, it's asked for its answer: see turn.cpp.
        !(turn.localTurn && (turn.searchedWhileTaken || turn.hasRead) &&
          t.at("name") == kSearchTool) &&
        !(turn.localTurn && turn.hasRead &&
          (t.at("name") == "pages__webpane_read" ||
           t.at("name") == "pages__webpane_snapshot")))
      rest.push_back(std::move(t));
  return rest;
}

// Keep the result of the tool that already ran. If the window can't list
// its tools twice, it may have changed pages: don't use the stale list.
string Session::refreshTools(Turn &turn) {
  for (int tries = 2; tries && !turn.toolsLost; --tries)
    try {
      turn.catalog = tools(turn);
      return {};
    } catch (...) {
      require(!turn.stopped);
      turn.toolsLost = tries == 1;
    }
  turn.catalog = json::array();
  turn.ownSearch = false;
  return string("\n\n") + kToolsLost;
}

string Session::approve(Turn &turn, json tool) {
  unique_lock lock(approval);
  turn.pending = "approval-" + TaskLog::mintIdentifier();
  turn.decision.reset();
  json options = json::array(
      {{{"optionId", "allow"}, {"name", "Allow once"}, {"kind", "allow_once"}},
       {{"optionId", "deny"}, {"name", "Deny"}, {"kind", "reject_once"}}});
  string toolCallId = tool.value("toolCallId", ""), title = tool.value("title", "");
  json message = {{"method", "session/request_permission"},
                  {"id", turn.pending},
                  {"params", {{"sessionId", turn.sid},
                              {"toolCall", tool},
                              {"options", options}}}};
  {
    lock_guard<mutex> guard(pendingPermissionGuard);
    turn.pendingPermission =
        PendingPermission{turn.pending, toolCallId, title, message};
  }
  auto &chat = *turn.chat;
  // Only true once permissionOpen below has actually run: the tail of
  // this function must then close it out and report "running" again,
  // but never when nothing was ever opened (a cancel that raced in
  // before any of this) - there is no open permission_close to match,
  // and never having been "waiting" means nothing needs undoing back to
  // "running" either.
  bool opened = false;
  // Logging the request, announcing "waiting" and sending the request
  // itself all happen under one taskStream critical section (never held
  // across the wait below, which releases approval and so must never be
  // blocking a concurrent peek on this lock either): a peek can only ever
  // see this permission as fully not-yet-open or fully open, never half.
  {
    lock_guard<mutex> stream(taskStream);
    // A cancel that raced in before this point (still under approval, so
    // nothing else can have changed stopped between here and the wait
    // below) means the turn is already ending: never log this request as
    // open, announce it as waiting, or actually send it - there is no
    // one left who could still be asked about it.
    if (!turn.stopped) {
      if (chat.task.isOpen()) {
        chat.task.permissionOpen(turn.pending, toolCallId);
        opened = true;
        sendTask(turn.sid, turn.chat->task, "waiting", nullopt,
                json{{"requestId", turn.pending},
                     {"toolCallId", toolCallId},
                     {"title", title}});
      }
      send(message);
      // Only now has the request line actually been written: a peek must
      // never re-send it before this point.
      lock_guard<mutex> guard(pendingPermissionGuard);
      if (turn.pendingPermission) {
        turn.pendingPermission->sent = true;
        turn.pendingPermission->deadline =
            chrono::steady_clock::now() + permissionTimeout();
      }
    }
  }
  // Another task can use the AI meanwhile. What's allowed is done at once, and
  // only the next question to the AI waits for a place again.
  leaveLine(turn);
  changed.wait_for(lock, permissionTimeout(),
                   [&] { return turn.stopped || turn.decision.has_value(); });
  // Test-only: widens the real gap between wait_for giving up just above
  // and resolved actually being set just below - pendingPermissionGuard
  // is free for the whole of it, so a peek (or session/list) landing
  // here relies entirely on PendingPermission's own deadline, never on
  // resolved, to know this request's wait is already over.
  testGate("SKINK_TEST_GATE_APPROVE_TIMEOUT");
  // A timeout (neither an answer nor a stop) is itself a decided outcome
  // ("expired" below): mark resolved right away, before the gate, so a
  // peek racing exactly this instant can never see "sent but not yet
  // resolved" and re-send a permission whose wait has already given up.
  // An answer or a stop already set resolved themselves, synchronously,
  // the moment they decided; this only covers the remaining timeout case.
  {
    lock_guard<mutex> guard(pendingPermissionGuard);
    if (turn.pendingPermission && !turn.pendingPermission->resolved &&
        !turn.stopped && !turn.decision.has_value())
      turn.pendingPermission->resolved = true;
  }
  // Test-only: widens the window between the wait above returning
  // and pending/resolved being fully torn down below, so a test can land
  // a peek deterministically inside it, including the timeout path.
  testGate("SKINK_TEST_GATE_APPROVE");
  string requestId = turn.pending;
  bool allowed = !turn.stopped && turn.decision.value_or(false);
  string outcome = turn.stopped                       ? "cancelled"
                   : !turn.decision.has_value() ? "expired"
                   : allowed                    ? "allowed"
                   : turn.replied               ? "replied"
                                                : "denied";
  turn.pending.clear();
  {
    // Covers a genuine timeout (nothing else has set resolved yet): the
    // answer handler and stop() already set it themselves, synchronously,
    // the instant they decide the outcome, so a peek racing the woken-up
    // worker here can never see "sent but not yet resolved" and re-send
    // an already-decided permission.
    lock_guard<mutex> guard(pendingPermissionGuard);
    if (turn.pendingPermission)
      turn.pendingPermission->resolved = true;
    turn.pendingPermission.reset();
  }
  turn.unanswered = outcome == "expired";
  turn.stoppedAsking = outcome == "cancelled";
  if (opened && chat.task.isOpen()) {
    lock_guard<mutex> stream(taskStream);
    chat.task.permissionClose(requestId, outcome);
    sendTask(turn.sid, turn.chat->task, "running");
  }
  // Gecko may return the page on any approval, including sharing a task.
  // Never hold the permission lock while asking the window.
  lock.unlock();
  if (allowed)
    pageReturned(turn);
  return outcome;
}
// "shop.example:8080" as the window writes it at the start of a site tool's name.
static string toolPage(const string &host) {
  string out;
  for (const unsigned char c : host)
    if (c < 0x80 && isalnum(c))
      out += static_cast<char>(tolower(c));
    else if (!out.empty() && out.back() != '_')
      out += '_';
  while (!out.empty() && out.back() == '_')
    out.pop_back();
  return out;
}
// Said by the agent: a small model blamed the pages.
constexpr const char *kLeftToThem =
    "Not done: the user is using the page now, so it was left to them. Nothing "
    "is wrong with any page. Answer now from what you already have. If they "
    "asked about several things, name each one you haven't checked yet, and "
    "don't say it wasn't found. Don't give a reason: they are told it after "
    "your answer.";
void Session::leavePage(Turn &turn, const string &name, const json &args,
                        const string &site, const string &shown,
                        const string &page) {
  turn.leftNote = name == "pages__webpane_open"
                      ? "Skink stopped before opening " +
                            (site.empty() ? "a page" : site) + "."
                      : "Skink left " + (site.empty() ? "this page" : site) +
                            " to you.";
  // shown goes beside the person's words. Cut, it would be wrong.
  turn.chat->leftUndone = {
      {"name", name},
      {"arguments", args},
      {"site", site},
      {"page", page},
      {"shown", siteText(shown.size() > 600 ? name : shown, 600)},
      {"closes", turn.closes}};
}
void Session::pageReturned(Turn &turn) {
  turn.hasRead = turn.searchedWhileTaken = false;
  // A yes need not return the page: the person may have used it again
  // while the question was up. Only the window can confirm the handover.
  if (turn.pageTaken) {
    try {
      turn.pageTaken = mcp(turn, "skink/page_used", json::object()).value("used", true);
    } catch (const exception &) {
      // Without confirmation the page is still theirs.
    }
    if (turn.pageTaken) {
      turn.takePage();
      return;
    }
  }
  // A page that was to be opened still hasn't been.
  auto &undone = turn.chat->leftUndone;
  if (undone.is_object() && undone.at("name") != "pages__webpane_open") {
    turn.leftNote.clear();
    undone = nullptr;
  }
}
static string noteText(const string &text) {
  static const regex noteMarks("\\[|\\]|\uFF3B|\uFF3D");
  return regex_replace(text, noteMarks, "");
}
string Session::repliedInstead(Turn &turn, const string &proposed,
                               const string &done) {
  turn.chat->proposed = noteText(proposed);
  turn.askedFirst = done.empty()
                        ? "Skink asked first, and hasn't done it."
                        : "Skink did the first part, asked about the rest, "
                          "and hasn't done that.";
  return "Not done. The user wrote back instead of answering, and their "
         "message comes next. It isn't a yes: if you still want to do this, "
         "make the call again and they'll be asked." +
         (done.empty() ? "" : "\n\nBefore that:" + done);
}
struct Session::Page : Tool {
  json def;
  Session &session;
  Turn &turn;
  Page(Session &session, Turn &turn, json t)
      : def(std::move(t)), session(session), turn(turn) {}
  string get_name() const override { return def.at("name"); }
  common_chat_tool get_definition() const override {
    // Page text is marked as the site's too. The small local model used the
    // tools as well with this as without.
    const bool marked = session.searches(turn) && siteTool(get_name()) && savedTool(def).is_null();
    return {get_name(),
            (marked ? siteWords : "") + def.value("description", ""),
            (observations() ? withObservation(def.at("inputSchema"))
                            : def.at("inputSchema")).dump()};
  }

  bool observations() const {
    return session.offersObservation(def);
  }

  string execute(const json &args) override {
    struct End {
      Session &session;
      Turn &turn;
      ~End() {
        if (turn.endsWithCall)
          session.stop(turn);
      }
    } end{session, turn};
    if (const auto origin = def.find("authoringSite"); origin != def.end() &&
        (get_name() == kSaveTopic || (get_name() == kSaveTool && session.browserClient && !session.browserApprovals)))
      return session.stageSiteSave(turn, get_name(), *origin, args);
    if (get_name() == kRunTool && session.browserClient && !session.browserApprovals)
      return session.runIndexedTool(turn, args);
    if (archiveTool(get_name()))
      return session.readArchive(turn, get_name(), args);
    if (observations() && args.contains(effectKey)) {
      json site = args;
      const auto proposal = site.at(effectKey);
      site.erase(effectKey);
      static const regex ref("e[0-9]{1,10}");
      string expected = "unknown";
      if (proposal.is_string()) {
        const auto &value = proposal.get_ref<const string &>();
        if (value == "mediaStart" || (value.size() <= 11 && regex_match(value, ref)))
          expected = value;
      }
      return session.execute(turn, get_name(), site, expected);
    }
    return session.execute(turn, get_name(), args);
  }
};
unique_ptr<Tool> Session::page(Turn &turn, json definition) {
  return make_unique<Page>(*this, turn, std::move(definition));
}
bool Session::asksForPerson(const string &key) {
  lock_guard<mutex> guard(userWordsGuard);
  return botChecks.contains(key);
}
void Session::noteBotCheck(const string &key, bool asks) {
  lock_guard<mutex> guard(userWordsGuard);
  if (asks)
    botChecks.insert(key);
  else
    botChecks.erase(key);
}
void Session::noteRecalled(LiveChat &chat, const vector<string> &texts) {
  // The browser may finish a hand run while the turn is still recalling.
  lock_guard<mutex> guard(userWordsGuard);
  // Enough for a long chat: about a hundred recalls.
  constexpr size_t most = 2000;
  auto &kept = chat.recalledTexts;
  for (const auto &text : texts)
    if (find(kept.begin(), kept.end(), text) == kept.end())
      kept.push_back(text);
  if (kept.size() > most)
    kept.erase(kept.begin(), kept.end() - most);
}
static bool validSearch(const json &args) {
  if (args.size() != 1 || !args.contains("query") || !args.at("query").is_string())
    return false;
  // Ignore whitespace and controls only for this emptiness check.
  return !foldText(args.at("query").get_ref<const string &>()).empty();
}

// Keep accents and whole words. Punctuation can separate typed words, but
// never silently discard extra characters or search operators in a query.
static bool typedSearch(const string &query, const set<u32string> &words) {
  // Search clips at 400. A cut through a word could send a different word.
  if (query.size() > 400)
    return false;
  u32string word;
  bool any = false;
  for (auto c : lower(codePoints(query))) {
    if (c != U' ') {
      word += c;
      any = true;
    } else if (!word.empty()) {
      if (!words.contains(word))
        return false;
      word.clear();
    }
  }
  return any && (word.empty() || words.contains(word));
}

void Session::LiveChat::noteSearchWords(const string &visible) {
  u32string word;
  for (auto c : lower(codePoints(visible))) {
    if (isWord(c) || isMark(c))
      word += c;
    else if (!word.empty()) {
      searchWords.insert(word);
      word.clear();
    }
  }
  if (!word.empty())
    searchWords.insert(word);
}

void Session::noteUserWords(const string &key, const string &visible,
                            bool typed) {
  constexpr size_t most = 200;
  lock_guard<mutex> guard(userWordsGuard);
  auto &words = userWords[key];
  words.terms.hear(visible);
  if (!typed)
    return;
  words.messages.push_back(visible);
  if (words.messages.size() > most)
    words.messages.erase(words.messages.begin());
}
void Session::LiveChat::noteTyped(const vector<string> &addresses) {
  constexpr size_t most = 50;
  typedAddresses.insert(typedAddresses.end(), addresses.begin(), addresses.end());
  if (typedAddresses.size() > most)
    typedAddresses.erase(typedAddresses.begin(), typedAddresses.end() - most);
}
void Session::noteTypedIntoPage(Turn &turn, const json &args) {
  const auto actions = args.find("actions");
  if (actions == args.end() || !actions->is_array())
    return;
  lock_guard<mutex> guard(userWordsGuard);
  for (const auto &action : *actions)
    if (action.is_object() && action.contains("text") &&
        action.at("text").is_string())
      userWords[turn.sid].terms.type(action.at("text"));
}
// Nothing learned about a site may name it, wherever else it turns up.
void Session::noteChosen(Turn &turn, const PageStep &step) {
  if (step.act != "choose")
    return;
  lock_guard<mutex> guard(userWordsGuard);
  for (const auto &name : {step.option, step.entry, step.group})
    userWords[turn.sid].terms.choose(name);
}
string Session::refusal(Turn &turn, const string &name, const json &args) {
  const auto &chat = *turn.chat;
  if (asksForPerson(turn.sid) && actsOnPage(name))
    return botCheckRefusal;
  vector<string> typed;
  {
    lock_guard<mutex> guard(userWordsGuard);
    typed = userWords[turn.sid].messages;
  }
  return disclosesMemory(outboundArguments(name, args, chat.recalledTexts),
                         chat.recalledTexts, typed)
             ? disclosureRefusal
             : "";
}
Permissions::Acting Session::acting(const string &origin) const {
  auto allowed = permissions.acting(origin);
  if (browserClient && !browserApprovals && !offersOnOwn) {
    if (allowed.limit > ActingLevel::WithOk)
      allowed.askBeforeRaising = true; // as if they had chosen nothing
    allowed.limit = min(allowed.limit, ActingLevel::WithOk);
    allowed.start = min(allowed.start, ActingLevel::WithOk);
  }
  return allowed;
}
// The site whose page the listed controls are for, as the window names it.
static json controlOrigin(const json &catalog) {
  for (const auto &t : catalog)
    if (t.at("name") == kControl)
      return t.value("/_meta/skink/origin"_json_pointer, json());
  return {};
}
// Why the page's controls can't be used now, or nothing. Said to the model,
// and as it is to the person.
string Session::controlRefusal(const Turn &turn) const {
  const json origin = controlOrigin(turn.catalog);
  try {
    if (origin.is_string() && !siteOrigin(origin).empty())
      return actingLevel(turn, origin) < ActingLevel::WithOk
                 ? "Skink can't control this page, because this site is set to "
                   "\u201cYou drive\u201d."
                 : "";
  } catch (...) {
    // Settings that can't be read might have said no.
  }
  return "Skink couldn't check whether it may control this page, so nothing was done.";
}
ActingLevel Session::actingLevel(const Turn &turn, const string &origin) const {
  const auto allowed = acting(origin);
  const auto &levels = turn.chat->levels;
  const auto it = levels.find(origin);
  return it != levels.end() && it->second.second == allowed
             ? min(it->second.first, allowed.limit)
             : allowed.start;
}
void Session::LeftNotice::remember(const SkippedSteps &candidate, bool stopped) {
  if (!stopped && original.empty() && ranges::any_of(candidate, [](const auto &s) {
        return !s.name.empty();
      }))
    original = candidate;
}

void Session::LeftNotice::defer(const SkippedSteps &steps) {
  if (original.empty())
    return;
  // Match each earlier control at most once. Two controls in the same
  // proposal can have the same name, and both were skipped.
  map<pair<string, string>, size_t> known;
  for (const auto *list : {&original, &deferred})
    for (const auto &step : *list)
      ++known[{step.name, step.action}];
  for (const auto &step : steps) {
    // Match the action and full name, never a shortened or missing label.
    auto &count = known[{step.name, step.action}];
    if (!step.name.empty() && count) {
      --count;
      continue;
    }
    deferred.push_back(step);
  }
}

void Session::logPageAction(Turn &turn, const string &key, const string &line,
                            bool starting) {
  lock_guard<mutex> stream(taskStream);
  try {
    if (auto &task = turn.chat->task; task.isOpen())
      task.pageAction(key, line, starting, turn.stepLines.size());
  } catch (...) {
    // Best effort like toolStep: keep reporting the live outcome on a full disk.
  }
}

static bool offersSiteSearch(const json &shown) {
  return ranges::any_of(shown, [](const json &tool) {
    return tool.at("name") == "pages__webpane_open" &&
           tool.value("inputSchema", json::object()).value("properties", json::object()).contains("search");
  });
}

static string visitHint(const json &shown) {
  string hint = " The address includes information from memory. Don't send private details. ";
  hint += offersSiteSearch(shown)
              ? "To search this site, use webpane_open with its home address and search. "
              : "To search this site, use its search box. ";
  return hint + "To follow a visible link, use webpane_snapshot and click its ref with webpane_act.";
}

Session::PageResult Session::actOnPage(Turn &turn, const json &call,
                                       const json &args, string &permission,
                                       const string &link) {
  constexpr const char *nothing = " Nothing was done.";
  PageResult out;
  const auto unmade = [&](const string &why) {
    out.unmade = true;
    out.text = why + nothing;
    return out;
  };
  vector<PageStep> steps;
  if (const string wrong = parseSteps(args, steps); !wrong.empty())
    return unmade(wrong);
  // Asked of the window, not of the model, which never sees this tool.
  const auto look = [&](const vector<PageStep> &at) -> json {
    json refs = json::array(), options = json::array();
    for (const auto &step : at) {
      refs.push_back(step.ref);
      options.push_back(step.act == "choose" ? json(step.option) : json());
    }
    json asked = {{"refs", refs}};
    if (ranges::any_of(options, [](const json &one) { return one.is_string(); }))
      asked["options"] = options;
    try {
      return mcp(turn, "tools/call",
                 {{"name", "webpane_targets"},
                  {"arguments", asked}});
    } catch (...) {
      return nullptr;
    }
  };
  const json found = look(steps);
  require(!turn.stopped);
  const auto page = livePage(found);
  if (!page)
    return unmade("The page beside the chat couldn't be checked, or no page is "
                  "open.");
  const auto levelNow = [&]() -> optional<ActingLevel> {
    try {
      return actingLevel(turn, page->origin);
    } catch (...) {
      return nullopt; // settings that can't be read might have said no
    }
  };
  const auto level = levelNow();
  if (!level)
    return unmade("How far you may act couldn't be read from the user's "
                  "settings.");
  if (*level < ActingLevel::WithOk) {
    const auto limit = acting(page->origin).limit;
    return unmade(
        "Clicking and typing on " + page->origin + " needs " +
        levelWords(ActingLevel::WithOk) + ". You're set to " +
        levelWords(*level) + " there. " +
        (limit < ActingLevel::WithOk
             ? "That's the most the user allows, and only they can change it: "
               "tell them what you'd do, or point them to it."
             : "You can ask for more with set_site_level, as far as " +
                   levelWords(limit) + "."));
  }
  if (const string wrong = describeSteps(found, steps); !wrong.empty()) {
    // The window can still name some controls. Don't turn an incomplete
    // list into instructions to replay; keep only the notice for a takeover.
    out.leftNotice = skippedSteps(steps, 0);
    return unmade(wrong);
  }
  // The outline is untrusted. Only the task's live document can establish
  // this match. Normal click checks bind the yes to that document and target.
  if (!link.empty()) {
    if (page->origin != siteOrigin(link) || steps.size() != 1 ||
        steps.front().role != "link" || steps.front().target.value("goes", json()) != link)
      return unmade(disclosureRefusal + visitHint(turn.shown));
    // Not a model effect: parseSteps treats that spelling as unsure. Like
    // unsure, this always asks alone, even at Do it for me.
    steps.front().effect = "open_link";
  }
  const auto leaveToThem = [&](const PageStep &step) {
    // An online chat can keep this attempted call in later turns, too.
    turn.chat->mayContinue = false;
    const string name = quotedName(step);
    if (ranges::find(turn.yours, name) == turn.yours.end())
      turn.yours.push_back(name);
  };
  for (const auto &step : steps)
    if (neverTypes(step))
      leaveToThem(step);
  if (any_of(steps.begin(), steps.end(), neverTypes))
    return unmade("You never type into password or card fields. Leave that "
                  "action out, and ask the user to fill in the field "
                  "themselves.");
  if (any_of(steps.begin(), steps.end(), tooLongEntry))
    return unmade("The name of the list, entry or group is too long to show "
                  "in a question in full. Leave that "
                  "action out, and ask the user to choose it themselves.");
  auto &denied = turn.chat->deniedPresses;
  const auto sameAs = [&](const PageStep &step) {
    return [press = deniedPress(*page, step)](const DeniedPress &past) {
      return press && past.same(*press);
    };
  };
  // A small model can be wrong about what fits. Ask about that live step
  // alone: neither the site's acting level nor a yes to other steps covers it.
  for (auto &step : steps) {
    step.pressPage = page->pressPage;
    const bool refused = turn.localTurn && turn.judge &&
                         ranges::any_of(denied, sameAs(step));
    if (refused && stillDenied(turn, *page, step)) {
      require(!turn.stopped);
      // Which of several it was: a small model takes the wrong row, and then
      // says that the right one has no button.
      const bool several = turn.heldRow = step.alike > 1;
      turn.heldBack = quotedName(step) +
                      (several ? " next to “" + step.near + "”" : "");
      // It sees its own try, and wrote "after clicking the button", more so
      // when told that nothing was tried. It copies a true sentence, and told
      // to answer first, it still gives what the page shows.
      return unmade(
          turn.heldBack + " is waiting for the user's yes. They said no to it "
          "earlier, and this message doesn't ask for it. " +
          (several ? "If they mean another " + quotedName(step) +
                         ", press that one, by its own ref. Otherwise: "
                   : "") +
          "Now write your answer in two parts. First, everything the page shows "
          "that helps with their message. Second, only if they want something "
          "that's behind that " + siteText(step.role, 40) +
          ", this sentence: \"I haven't pressed " + turn.heldBack +
          ", because you said no to it. Ask me to if you'd like me to now.\"");
    }
    // Asking for it after a no brings the question back, never the press.
    step.doubted = refused || notAskedFor(turn, *page, step);
  }
  require(!turn.stopped);
  // The step as the page has it now, or nothing if the page is another one or
  // the element is gone.
  const auto lookAgain = [&](const PageStep &step) -> optional<PageStep> {
    const json now = look({step});
    const auto still = livePage(now);
    if (!still || still->origin != page->origin ||
        still->document != page->document)
      return nullopt;
    vector<PageStep> one = {step};
    one[0].alwaysAsks.clear();
    if (!describeSteps(now, one).empty() || tooLongEntry(one[0]))
      return nullopt;
    one[0].pressPage = still->pressPage;
    return one[0];
  };
  auto &confirmed = turn.chat->confirmedPresses;
  const auto ask = [&](vector<PageStep> &shown) {
    for (auto &step : shown)
      if (auto press = buttonPress(*page, step))
        step.repeat = ranges::find(confirmed, *press) != confirmed.end();
    json request = call;
    request["_meta"]["skink"]["ask"] = question(*page, shown);
    try {
      permission = approve(turn, request);
    } catch (...) {
      if (turn.stepLines.empty())
        throw;
      permission = "expired"; // the steps before it still have to be told
    }
    if (permission == "denied" || permission == "allowed")
      for (const auto &step : shown) {
        std::erase_if(denied, sameAs(step));
        auto press = deniedPress(*page, step);
        if (permission == "allowed" || !press)
          continue;
        if (denied.size() >= 64)
          denied.pop_front();
        denied.push_back(std::move(*press));
      }
    return permission == "allowed";
  };
  // Says in the chat what became of a step, at once: a crash or a stop right
  // after it can't lose what was done.
  const string key = call.at("toolCallId");
  const auto tellLine = [&](const string &line, StepEnd end,
                            const string &noted = "") {
    json shown = {{"toolCallId", key}, {"status", "in_progress"}};
    lock_guard<mutex> stream(taskStream);
    if (end == StepEnd::Doing) {
      shown["_meta"]["skink"]["step"] = line;
    } else {
      const char *status = end == StepEnd::Done   ? "completed"
                           : end == StepEnd::Left ? "skipped"
                                                  : "failed";
      turn.stepLines.push_back({{"text", line}, {"status", status}});
      // One that may have happened counts. One known not to have doesn't.
      if (end == StepEnd::Done || end == StepEnd::Unknown) {
        turn.done.push_back(noted.empty() ? line : noted);
        turn.didStep = true;
      }
      try {
        if (auto &task = turn.chat->task; task.isOpen())
          task.toolStep(key, noted.empty() ? line : noted, status, end == StepEnd::Unknown,
                        turn.stepLines.size() - 1);
      } catch (...) {
        // The step has happened. Not being able to save a line about it, on a
        // full disk, must not end the turn as if it hadn't.
      }
    }
    if (!turn.stepLines.empty())
      shown["_meta"]["skink"]["steps"] = turn.stepLines;
    update(turn.sid, "tool_call_update", shown);
  };
  // Only the live step names the entry and group, not the saved task or later messages.
  const auto noted = [](PageStep step, StepEnd end) {
    step.entry.clear();
    step.group.clear();
    return stepLine(step, end);
  };
  const auto tell = [&](const PageStep &step, StepEnd end) {
    if (turn.siteTrace && end == StepEnd::Done)
      turn.siteTrace->act(page->origin, step.act, step.role, step.name, step.under, step.key, step.text);
    tellLine(stepLine(step, end), end, noted(step, end));
  };
  constexpr const char *partly =
      "Skink did part of that, then stopped. Look at the page before going "
      "on.";
  // A takeover can also be reported after a step was deferred for a fresh
  // look. Keep the earliest unattempted step, never a completed one.
  const auto remaining = [&](size_t from) {
    if (!out.leftOn.empty())
      return;
    out.leftOn = page->origin;
    out.leftNotice = skippedSteps(steps, from);
    for (size_t j = from; j < steps.size(); ++j)
      out.leftSteps += (j == from ? "" : ", then ") + steps[j].words(false);
  };
  const auto leaveUndone = [&](size_t from) {
    if (from >= steps.size())
      return;
    remaining(from);
    for (size_t j = from; j < steps.size(); ++j)
      turn.undoneSteps += (j == from ? "" : ", then ") + steps[j].words(false);
    turn.undoneShown = skippedSteps(steps, from);
    if (!turn.stopped)
      turn.chat->leftNotice.defer(turn.undoneShown);
  };
  // A step that always asks never shares a yes: a list ends before it, it gets
  // a question of its own, and nothing after it was planned for the page it
  // leaves behind.
  size_t listStart = 0, listEnd = 0;
  const auto tellLeft = [&](size_t from) {
    size_t end = from + 1;
    if (!alwaysAsks(steps[from]))
      while (end < steps.size() && !alwaysAsks(steps[end]))
        ++end;
    tellLine(leftLine(steps[from], end - from, from > listStart), StepEnd::Left);
  };
  bool listAsked = false, lookFirst = false;
  turn.undoneSteps.clear(); // these take their place
  turn.undoneShown.clear();
  // Nobody would be asked about this press by itself: it goes ahead, or shares
  // one yes with others. So only the model's word says it's harmless, given
  // beside everything else it had to think about.
  const auto secondLook = [&](PageStep &step, bool onOwn) {
    // At "Do it for me" plain words that send nothing just go in, also when
    // the AI isn't sure what typing them does.
    if (step.act == "type" && step.effect == "unsure" &&
        step.alwaysAsks.empty() && onOwn)
      step.effect = "none";
    // Some lists send their form as soon as something is chosen, and nothing
    // on the page says so. The window says whether this is a list from the
    // element itself, in role, never from what a page calls it.
    if (step.act == "choose" && !alwaysAsks(step) && onOwn)
      step.effect = "unsure";
    // An arrow moves a closed list's own choice, and a click in one whose
    // entries all show chooses the one under it: the same reason choose
    // always asks. Unlike a click elsewhere, nothing here waits on the
    // model's own word that it's harmless.
    if (!alwaysAsks(step) && onOwn &&
        ((step.act == "press" && step.key.starts_with("Arrow") &&
          step.role == "combobox") ||
         (step.act == "click" && step.role == "option")))
      step.effect = "unsure";
    if (!alwaysAsks(step) &&
        (step.act == "click" || step.key == "Enter" || step.key == "Space") &&
        (steps.size() > 1 || (onOwn && !turn.asksEachPress)) &&
        !surelyHarmless(turn, *page, step))
      step.effect = "unsure";
  };
  string report, ended;
  for (size_t i = 0; i < steps.size(); ++i) {
    auto &step = steps[i];
    const string n = "\n" + to_string(i + 1) + ". ";
    // Use one level for both decisions: a raise between them must not skip
    // both the individual question and the list question. Still check for a
    // lower level before asking and before acting.
    const bool onOwn = i < listEnd ? !listAsked
                                   : ended.empty() && levelNow() == ActingLevel::OnOwn;
    if (ended.empty() && !(listAsked && i < listEnd))
      secondLook(step, onOwn);
    testGate("SKINK_TEST_GATE_AFTER_LOOK");
    const bool alone = alwaysAsks(step);
    // The person can change their mind between steps, or while a question is up.
    const auto lowered = [&](bool asked) {
      const auto now = levelNow();
      if (turn.stopped)
        ended = "the user stopped it";
      else if (!now || *now < ActingLevel::WithOk ||
               (!asked && *now < ActingLevel::OnOwn))
        ended = "the user lowered how far you may act on this site";
      if (!ended.empty())
        tellLeft(i);
      if (!ended.empty())
        out.reply = i > 0 ? partly : didNot(step, false);
      return !ended.empty();
    };
    const auto changed = [&] {
      remaining(i);
      report += n + "Skipped: " + step.words() + ". Why: " + skipped("stale") +
                ".";
      tell(step, StepEnd::Not);
      ended = turn.stopped ? "the user stopped it" : "an earlier step didn't happen";
      out.reply = i > 0 ? partly : didNot(step, true);
      leaveUndone(i + 1);
    };
    if (ended.empty()) {
      const bool starts = alone || i >= listEnd;
      if (starts)
        listStart = i;
      if (starts && !lowered(true)) {
        vector<PageStep> shown;
        if (alone) {
          // Earlier steps may have changed what it says or does.
          if (i > 0) {
            const auto now = lookAgain(step);
            if (!now) {
              changed();
              continue;
            }
            step = *now;
            if (neverTypes(step)) {
              report += n + "Skipped: " + step.words() +
                        ". Why: it's a password or card field now, and you "
                        "never type into those.";
              tell(step, StepEnd::Left);
              leaveToThem(step);
              ended = "an earlier step didn't happen";
              out.reply = partly;
              leaveUndone(i + 1);
              continue;
            }
          }
          // Before anyone is asked: the AI may have forgotten a box, or mean
          // to leave it. Which one matters isn't for Skink to say.
          string beside;
          for (const auto &name : step.empty)
            beside += (beside.empty() ? "" : ", ") + json(name).dump();
          if (step.act == "click" && !beside.empty() &&
              turn.emptyTold.insert(step.name + "\n" + beside).second) {
            report += n + "Not done yet: " + step.words() +
                      ". Empty beside it: " + beside +
                      ". Fill in what the user gave for it, or send the same "
                      "action again if it's meant to be empty.";
            leaveUndone(i);
            if (i == 0) {
              out.unmade = true;
              out.text = "Nothing was done." + report;
              return out;
            }
            lookFirst = true;
            ended = "look at the page again first, then propose it anew";
            continue;
          }
          shown = {step};
        } else {
          listAsked = !onOwn ||
                      (turn.asksEachPress &&
                       any_of(steps.begin() + i, steps.end(),
                              [](const auto &s) { return s.act != "type"; }));
          for (listEnd = i; listEnd < steps.size(); ++listEnd) {
            if (listAsked && listEnd > i)
              secondLook(steps[listEnd], onOwn);
            if (alwaysAsks(steps[listEnd]))
              break;
            shown.push_back(steps[listEnd]);
          }
        }
        if ((alone || listAsked) && !ask(shown)) {
          tellLeft(i);
          // Dispatch consumed the old offer. Stop at a later question leaves
          // only this step and the ones after it, never the completed prefix.
          if (turn.stoppedAsking && turn.returning && turn.didStep) {
            remaining(i);
            // A fresh proposal may add to an earlier unattempted list.
            turn.chat->leftNotice.defer(out.leftNotice);
          }
          if (permission == "replied") {
            string rest;
            for (size_t j = i; j < min(steps.size(), i + 10); ++j)
              rest += (rest.empty() ? "" : ", then ") + steps[j].words(false);
            out.text = repliedInstead(turn, rest + " on " + page->origin, report);
            return out;
          }
          const bool expired = permission == "expired";
          out.text = notAllowed(turn.unanswered);
          out.reply = expired ? "There was no answer, so Skink didn't do that."
                              : "Skink didn't do that.";
          if (!report.empty()) {
            out.text += "\n\nBefore that:" + report;
            out.reply = expired ? "Skink did the first part. There was no answer "
                                  "about the rest, so Skink left it."
                                : "Skink did the first part and left the rest.";
          }
          return out;
        }
      }
    }
    // Exactly what they were shown, or nothing. How far Skink may go is read
    // last, because looking takes time too.
    optional<PageStep> now;
    if (ended.empty()) {
      now = lookAgain(step);
      lowered(alone || listAsked);
    }
    if (!ended.empty()) {
      report += n + "Not done: " + ended + ".";
      continue;
    }
    if (!now || now->target != step.target) {
      changed();
      continue;
    }
    noteTypedIntoPage(turn, {{"actions", json::array({step.request()})}});
    noteChosen(turn, step);
    // It may happen even if the turn is stopped before saying so. What was left
    // to the person must never be offered again after that, not even as "the
    // rest of what you asked": going through the request again could do it twice.
    // Only a step that certainly didn't happen leaves it as it was.
    const auto before = pair(turn.takingUp, turn.chat->leftUndone);
    for (json *undone : {&turn.takingUp, &turn.chat->leftUndone})
      if (undone->is_object() && undone->at("name") == "pages__webpane_act")
        *undone = nullptr;
    tell(step, StepEnd::Doing);
    testGate("SKINK_TEST_GATE_ACT");
    logPageAction(turn, key, noted(step, StepEnd::Unknown), true);
    json r;
    bool sent = true;
    json about = {{"origin", page->origin},
                  {"document", page->document},
                  // Only for a step that had a question of its own. A yes to a
                  // list never covers one that turns out to need that.
                  {"approved", alone},
                  {"expect", step.target}};
    // The window can finish a step the person agreed to even if they switch
    // tasks. This never upgrades a list's approval.
    if (severalTasks)
      about["finishAfterSwitch"] = alone || listAsked;
    try {
      r = mcp(turn, "tools/call",
              {{"name", "webpane_act"},
               {"arguments", {{"actions", json::array({step.request()})}}},
               {"_meta", {{"skink", about}}}});
      require(r.is_object());
    } catch (const NotSent &) {
      sent = false;
      r = {{"structuredContent", {{"ok", false}, {"reason", "unsent"}}}};
    } catch (...) {
      // No answer, or stopped while waiting for one: it may or may not have
      // happened, and the steps before it did.
      r = json::object();
    }
    if (sent) {
      turn.chat->leftNotice.clear();
      turn.triedStep = true;
    }
    string said;
    const json content = r.value("content", json::array());
    for (const auto &part : content)
      if (part.is_object() && part.value("type", json()) == "text" &&
          part.contains("text") && part.at("text").is_string())
        said += part.at("text").get<string>();
    const json facts = r.value("structuredContent", json::object());
    // The window's own words, when it kept Skink off the page or the page
    // turned out to be a bot check, go through as they are.
    const auto check = showsBotCheck("pages__webpane_act", said);
    if ((facts.is_object() && facts.contains("skink")) || (check && *check)) {
      out.text = out.seen = said;
      const bool taken =
          facts.is_object() && facts.value("skink", json()) == "page_in_use";
      if (taken) {
        tellLeft(i);
        if (turn.localTurn)
          out.text = kLeftToThem;
        turn.takePage();
        remaining(i);
      } else {
        tell(step, StepEnd::Unknown);
      }
      if (!report.empty()) {
        out.text += "\n\nBefore that:" + report;
        if (!taken)
          out.reply = partly;
      }
      return out;
    }
    if (r.value("isError", json(false)) == false && facts.is_object() &&
        facts.value("ok", json()) == true) {
      report += n + "Done: " + step.words() + ".";
      // The page key on the receipt is from the browser at dispatch, not
      // from the model or the prior question. A same-document URL change
      // between the check and dispatch mustn't credit a press to either.
      if (auto press = buttonPress(*page, *now);
          press && facts.value("pressPage", json()) == press->page &&
          (press->alike > 1 || facts.value("pressContext", json()) == press->context)) {
        std::erase(confirmed, *press);
        if (confirmed.size() >= 64)
          confirmed.pop_front();
        confirmed.push_back(std::move(*press));
      }
      turn.movedOn = true;
      // What's typed or chosen may not be in the next look, so it isn't
      // compared. The window has checked it.
      if (step.act == "type" || step.act == "choose")
        turn.chat->look = {};
      else
        turn.chat->pressedSince = quotedName(step);
      turn.unseenStep = turn.localTurn;
      turn.changedNothing.clear();
      turn.laterSiteResult.clear();
      tell(step, StepEnd::Done);
      if (alone && i + 1 < steps.size()) {
        lookFirst = true;
        leaveUndone(i + 1);
        ended = "look at the page again first, then propose it anew";
      }
      continue;
    }
    const json reason =
        facts.is_object() ? facts.value("reason", json()) : json();
    report += n + "Skipped: " + step.words() + ". Why: " +
              skipped(reason.is_string() ? reason.get<string>() : "") + ".";
    const auto end = endFor(reason.is_string() ? reason.get<string>() : "");
    tell(step, end);
    if (end == StepEnd::Not)
      tie(turn.takingUp, turn.chat->leftUndone) = before;
    if (reason == "stale" || reason == "changed")
      remaining(i);
    if (reason == "private")
      leaveToThem(step);
    if (i > 0)
      out.reply = partly;
    else if (end == StepEnd::Not)
      out.reply = didNot(step, reason == "changed" || reason == "stale");
    // Later steps were planned for a page where this one worked.
    ended = turn.stopped ? "the user stopped it" : "an earlier step didn't happen";
    leaveUndone(i + 1);
  }
  out.failed = !ended.empty() && !lookFirst;
  out.text = (ended.empty() ? "Finished." : "Stopped partway.") + report +
             "\nThe page may have changed. Take a fresh webpane_snapshot before "
             "acting again.";
  return out;
}
Session::PageResult Session::setSiteLevel(Turn &turn, const json &call,
                                          const json &args,
                                          string &permission) {
  PageResult out;
  const auto unmade = [&](const string &why) {
    out.unmade = true;
    out.text = why;
    return out;
  };
  const auto to = levelFromName(args.value("level", json()));
  if (!to)
    return unmade("level must be guide, act_with_ok or act_on_own.");
  const json reason = args.value("reason", json());
  if (!reason.is_string() || reason.get<string>().find_first_not_of(
                                 " \t\r\n") == string::npos)
    return unmade("Give a short reason; the user sees it.");
  json found;
  try {
    found = mcp(turn, "tools/call",
                {{"name", "webpane_targets"},
                 {"arguments", {{"refs", json::array()}}}});
  } catch (...) {
    if (turn.stopped)
      throw;
  }
  const auto page = livePage(found);
  if (!page)
    return unmade("Open the site first. Nothing changed.");
  const json named = args.value("origin", json());
  if (!named.is_null() && named != "" && named != page->origin &&
      named != page->origin + "/")
    return unmade("You can only change this for the site that's open, " +
                  page->origin + ". Nothing changed.");
  const auto tooFar = [&](ActingLevel limit) {
    if (!offersOnOwn && limit == ActingLevel::WithOk)
      return unmade("Skink always asks first here, and nobody can change that "
                    "yet. Nothing changed.");
    return unmade("The most the user allows on " + page->origin + " is " +
                  levelWords(limit) +
                  ". Only they can allow more, so ask them. Nothing changed.");
  };
  Permissions::Acting allowed;
  ActingLevel from;
  try {
    allowed = acting(page->origin);
    from = actingLevel(turn, page->origin);
  } catch (...) {
    return unmade("How far you may act couldn't be read from the user's "
                  "settings. Nothing changed.");
  }
  if (*to > allowed.limit)
    return tooFar(allowed.limit);
  if (*to > from && allowed.askBeforeRaising) {
    auto &refused = turn.chat->raisesDenied;
    const auto before = refused.find(page->origin);
    if (before != refused.end() && before->second == allowed)
      return unmade("The user already said no to this on " + page->origin +
                    ", so they weren't asked again. Only they can change it "
                    "now, with the slider for this site. Nothing changed.");
    json request = call;
    request["_meta"]["skink"]["ask"] = {
        {"kind", "level"},
        {"browser",
         {{"origin", page->origin},
          {"from", levelName(from)},
          {"to", levelName(*to)}}},
        {"agent", {{"why", shorten(reason, 300)}}}};
    permission = approve(turn, request);
    if (permission == "replied") {
      out.text = repliedInstead(turn, "act on " + page->origin + " as " +
                                          levelWords(*to));
      return out;
    }
    if (permission != "allowed") {
      if (permission == "denied")
        turn.chat->raisesDenied[page->origin] = allowed;
      out.text = notAllowed(turn.unanswered);
      out.reply = permission == "expired"
                      ? "There was no answer, so Skink didn't do that."
                      : "Skink didn't do that.";
      return out;
    }
    // They may have lowered the limit while the question was up.
    allowed = acting(page->origin);
    if (*to > allowed.limit)
      return tooFar(allowed.limit);
  }
  turn.chat->levels[page->origin] = {*to, allowed};
  out.failed = false;
  out.level = {page->origin, *to};
  out.text = "Now set to " + levelWords(*to) + " on " + page->origin +
             ". With the user, use the words in quotes, not the name in "
             "brackets.";
  return out;
}
constexpr size_t kLongestSiteSearch = 200;
bool siteGuidesOn() { return environmentVariable("SKINK_SITE_GUIDES") == "1"; }
bool siteSuggestionsOn() {
  return environmentVariable("SKINK_SITE_SUGGESTIONS") == "1";
}
string Session::siteNotes(Turn &turn, const string &tool, const string &text) {
  const bool steps = turn.useSteps && memoryEnabled;
  if ((!siteGuidesOn() && !steps) || tool != "pages__webpane_open")
    return {};
  const string site = siteOrigin(openedPage(text));
  if (site.empty())
    return {};
  // The site's own guide first: where both say something, its word counts.
  string notes = publisherNotes(turn, site);
  if (site != turn.guidedSite) {
    turn.guidedSite = site;
    notes += siteGuides.shown(site, steps) + savedToolNotes(turn, site);
  }
  return notes;
}

// A unique ref is only a candidate. Never use page text as permission or
// send the model's proposed address to the page to find out if it matches.
static string linkRef(const string &outline, const string &url) {
  const string marker = " -> " + url + " [ref=";
  const auto pos = outline.find(marker);
  if (pos == string::npos || pos != outline.rfind(marker))
    return {};
  const auto start = pos + marker.size();
  const auto end = outline.find(']', start);
  if (end == string::npos || end - start > 12)
    return {};
  const string ref = outline.substr(start, end - start);
  static const regex form("e[0-9]{1,11}");
  return regex_match(ref, form) ? ref : "";
}

// A host Skink navigated to during this question doesn't count as already
// open. A bare domain names its www site too, as in SiteGuides::named.
bool Session::expectedToolSite(const Turn &turn, const string &origin) {
  return origin == "https://" + turn.initialAddress || placeTyped(turn.placesNow, origin) ||
         (origin.starts_with("https://www.") && placeTyped(turn.placesNow, "https://" + origin.substr(12)));
}

// The directory is not a second execution path. Resolve the offered revision,
// open its site normally, then dispatch through the existing saved page tool.
string Session::runIndexedTool(Turn &turn, const json &args) {
  constexpr auto unavailable = "That saved tool isn't available. Nothing ran.";
  if (turn.stopped || turn.pageTaken || turn.chat->denied || turn.queuedReceipt() ||
      !args.is_object() || args.size() != 3 || !args.value("input", json()).is_object())
    return unavailable;
  for (const auto &entry : turn.siteIndex) {
    const auto &saved = entry.at("saved");
    const string origin = saved.at("origin"), host = origin.substr(8);
    if (args.value("site", json()) != origin || args.value("name", json()) != saved.at("name"))
      continue;
    if (!savedToolStands(turn, saved))
      return unavailable;
    const string name = siteToolStart(host) + saved.at("name").get<string>();
    const auto &input = args.at("input");
    if (const auto why = refusal(turn, name, input); !why.empty())
      return why;
    ToolOpen opened;
    if (turn.shownAddress != host || turn.listedAddress != host) {
      execute(turn, "pages__webpane_open", {{"url", origin + "/"}}, {}, saved, &opened);
      if (!opened.origin.empty() && (opened.origin != origin || turn.listedAddress != host))
        return "The page changed. The saved tool did not run.";
      if (opened.origin.empty() || turn.pageTaken || turn.chat->denied || !turn.terminalReply.empty() ||
          turn.stopped || !savedToolStands(turn, saved))
        return unavailable;
    }
    // Pass the answer only to this dispatch of the same revision, not to the turn.
    return execute(turn, name, input, {}, saved, nullptr, opened.approved);
  }
  return unavailable;
}

string Session::execute(Turn &turn, const string &requested, const json &given,
                        const string &expectedEffect, const json &indexed, ToolOpen *opening, bool approvedOpen) {
  string name = requested, link;
  require(!turn.stopped && !turn.looks && given.is_object());
  constexpr auto keptMessage =
      "The person chose to keep the page open. Do not ask again this turn.";
  const auto queued = turn.queuedReceipt();
  if (!queued && turn.keptOpen && name == "pages__webpane_close")
    return keptMessage;
  {
    lock_guard<mutex> stream(taskStream);
    turn.closes = turn.chat->closes;
  }
  json args = given;
  // Opens an address the site's guide gave, and whether that's a search.
  bool fromGuide = false, guidedSearch = false;
  bool siteSearch = false; // looks for something with a site's own search
  if (!queued && name == "pages__webpane_open" && args.contains("url") &&
      args.at("url").is_string()) {
    // Before anything is shown, logged, asked or opened, so all of it is about
    // the address that opens.
    auto &task = *turn.chat;
    const string wanted = fullAddress(args.at("url"));
    for (auto &typed : turn.typedNow)
      if (const string copy = typedCopy(turn.asked, wanted, typed); copy != typed) {
        replace(task.typedAddresses.begin(), task.typedAddresses.end(), typed, copy);
        typed = copy;
      }
    const bool steps = turn.useSteps && memoryEnabled;
    const bool here = (siteGuidesOn() || steps) && !turn.guidedSite.empty() &&
                      siteOrigin(wanted) == turn.guidedSite;
    const bool search = here && siteGuides.searching(wanted, steps);
    const bool guided = search || (here && steps && siteGuides.names(wanted));
    const string address =
        asTyped(wanted, {turn.typedNow, task.typedAddresses, turn.typedOpened},
                task.seenSites, guided);
    if (opening && withRootPath(address) != indexed.at("origin").get<string>() + "/")
      return "The address changed. The saved tool did not run.";
    if (turn.keepPage && withRootPath(address) == turn.requestedAddress)
      return "Skink already opened that address before this retry. The current "
             "page may have changed. It was left in place.";
    fromGuide = guided && address == wanted;
    guidedSearch = search && fromGuide;
    args["url"] = address;
    // Words for the site's own search. The window finds its box on this page and
    // opens the results, without typing on it. A page they typed themselves is
    // opened as it is, and so is any page when the window doesn't offer this.
    const bool offered = offersSiteSearch(turn.shown);
    const auto same = [&](const string &typed) {
      return withRootPath(fullAddress(typed)) == withRootPath(address);
    };
    const bool typedPage = any_of(turn.typedNow.begin(), turn.typedNow.end(), same) ||
                           any_of(task.typedAddresses.begin(), task.typedAddresses.end(), same);
    if (args.contains("search") &&
        (!offered || !args.at("search").is_string() ||
         args.at("search").get<string>().find_first_not_of(" \t\r\n") == string::npos ||
         ((address != wanted || typedPage) &&
          address.find_first_of("/?#", address.find("://") + 3) < address.size() - 1)))
      args.erase("search");
    siteSearch = args.contains("search");
    // Resolve a refused bare address before logging it. A link is a press,
    // never an exception to the disclosure check on opening an address.
    const string origin = siteOrigin(address);
    if (!opening && !turn.linkOutline.empty() && !task.denied && !turn.pageTaken &&
        !guidedSearch && given.size() == 1 && given.at("url") == address &&
        turn.visitSites.contains(origin) && address.starts_with(origin + "/") &&
        ranges::any_of(turn.shown, [](const json &t) {
          return t.at("name") == "pages__webpane_act";
        }) &&
        refusal(turn, name, args) == disclosureRefusal &&
        !disclosesMemory(address.substr(origin.size()), task.recalledTexts, {})) {
      if (const string ref = linkRef(turn.linkOutline, address); !ref.empty()) {
        name = "pages__webpane_act";
        link = address;
        fromGuide = false;
        const json click = {{"do", "click"}, {"ref", ref},
                            {"why", "Open this link."}, {"effect", "unsure"}};
        args = {{"actions", json::array({click})}};
      }
    }
    if (link.empty())
      turn.typedOpened.push_back(address);
  }
  string key = "tool-" + TaskLog::mintIdentifier();
  json call = {{"toolCallId", key},
               {"title", name},
               {"kind", "other"},
               {"status", "pending"},
               {"rawInput", args}};
  const string site =
      name == "pages__webpane_open" && args.contains("url") &&
              args.at("url").is_string()
          ? siteOf(args.at("url"))
          : "";
  // A site's tool is named from the record of the open page, and only while
  // that's still the page the model was shown and the tool belongs to it.
  const string stepSite =
      !siteTool(name) ? site
      : (!indexed.is_null() || turn.listedHost == turn.shownHost) &&
              siteToolFrom(name, turn.listedHost)
          ? turn.listedHost
          : "";
  // What the person watching reads instead of the tool's name.
  const auto describe = [&](json &update, const char *status) {
    if (auto step = stepText(name, stepSite, status); !step.empty())
      update["_meta"]["skink"]["step"] = step;
  };
  describe(call, "pending");
  auto &chat = *turn.chat;
  {
    // Logged before it's sent, both under one lock: see the text-chunk
    // lambda in turn.cpp for why. The live update keeps the call's full,
    // uncapped title and rawInput regardless of what the log itself caps
    // them to.
    lock_guard<mutex> stream(taskStream);
    if (chat.task.isOpen()) {
      chat.task.toolCall(key, name, "other", stepSite);
      chat.task.toolStatus(key, "pending");
    }
    update(turn.sid, "tool_call", call);
  }
  string text, playback;
  bool kept = false;
  bool readAfterCheck = false, savedCheck = false, openedCheck = false;
  bool failed = true, sentBack = false, unmade = false, left = false,
       called = false, ran = false, does = false;
  json done = {{"toolCallId", key}};
  turn.stepLines = json::array();
  json capturedPassage; // see tools/passage.h
  const bool control = turn.spoken && name == kControl;
  const bool startsPlaying = control && args.contains("action") && args.at("action") == "play";
  // Set only when a permission was actually asked for this call, so the
  // final tool_call_update (success, failure or the catch below) can carry
  // the same _meta.skink.permission a later replay computes from the log.
  string permissionOutcome;
  try {
    const auto denied = [&] {
      if (opening) {
        const string origin = indexed.at("origin");
        // An open is never an acting grant, which belongs to the loaded document.
        if (!expectedToolSite(turn, origin)) {
          json question = call;
          question["title"] = "the step “Open " + origin.substr(8) + " for the saved tool " +
                             indexed.at("name").get<string>() + "”";
          permissionOutcome = approve(turn, std::move(question));
          return permissionOutcome != "allowed" || !savedToolStands(turn, indexed);
        }
      }
      // The old UI guards what its own tools send. It never sees the agent's
      // search. The new one leaves asking to the agent, whoever searches.
      const bool disclosure =
          turn.chat->recalled &&
          (!browserClient ||
           (name == kSearchTool && (turn.ownSearch || !browserApprovals)) ||
           (guidedSearch && turn.useSteps) ||
           // A site's own search tells that site what's looked for. It asks
           // even about words the person typed: a web search doesn't.
           (siteSearch && !browserApprovals));
      // Skink offered this address with a gap for words, so what fills it is
      // asked about like a web search.
      if (disclosure && browserClient && guidedSearch && !siteSearch) {
        const string url = args.at("url");
        string words = url.substr(min(url.find('=', url.find('?')), url.size() - 1) + 1);
        replace(words.begin(), words.end(), '+', ' ');
        if (typedSearch(percentDecoded(words), chat.searchWords))
          return false;
      }
      if (disclosure && browserClient && !browserApprovals && name == kSearchTool) {
        if (typedSearch(args.at("query").get_ref<const string &>(), chat.searchWords))
          return false;
        if (chat.lookedInCompletedTasks)
          call["_meta"]["skink"]["lookedInCompletedTasks"] = true;
      }
      const auto ask = [&] {
        permissionOutcome = approve(turn, call);
        return permissionOutcome == "allowed";
      };
      // Starting sound is the person's to agree to each time, whatever a site's
      // setting allows. The setting may change while the question is up.
      if (startsPlaying) {
        call["_meta"]["skink"]["ask"] = {
            {"kind", "control"},
            {"browser", {{"origin", controlOrigin(turn.catalog)}, {"action", "play"}}}};
        return !ask() || !controlRefusal(turn).empty();
      }
      if (browserApprovals || !siteTool(name))
        return disclosure && !ask();
      const auto it = find_if(turn.catalog.begin(), turn.catalog.end(),
                              [&](auto &t) { return t.at("name") == name; });
      if (it == turn.catalog.end())
        return true;
      // Skink's own is asked about on every run, with the exact input, whatever
      // the site's setting allows without asking. Except one that only reads: the
      // window holds it to that, whatever its code tries, and a window that can't
      // refuses it. What it's given was checked for memories, as any call is.
      if (const auto saved = savedTool(*it); !saved.is_null()) {
        call["_meta"]["skink"]["savedTool"] = saved;
        if (onlyReads(saved) && (approvedOpen || expectedToolSite(turn, saved.at("origin"))))
          return false;
        return !ask();
      }
      const auto decision = permissions.decide(*it);
      if (decision == Permissions::Decision::Refuse)
        return true;
      // In the new UI every use asks, for any model, whatever was saved.
      if (!disclosure && !browserClient &&
          decision == Permissions::Decision::Allow)
        return false;
      return !ask() ||
             permissions.decide(*it) == Permissions::Decision::Refuse;
    };
    const auto noteCheck = [&](const string &seen, const string &savedPage = {}) {
      if (const auto check = showsBotCheck(name, seen, savedPage)) {
        if (!*check) {
          noteBotCheck(turn.sid, false);
        } else {
          const bool alreadyWaiting = asksForPerson(turn.sid);
          noteBotCheck(turn.sid, true);
          // Keep acting tools refused until a normal tool result confirms
          // the new page. A second check on that read goes to the person.
          // A press may already have worked. Don't let the model retry it
          // on the strength of a changed title, even after a fresh read.
          if (name != "pages__webpane_act" && !alreadyWaiting && !chat.denied &&
              !turn.pageTaken && turn.terminalReply.empty() && checkMovedOn(turn)) {
            readAfterCheck = true;
            savedCheck = !savedPage.empty();
            return;
          }
          // Only the person may pass it.
          chat.denied = true;
          turn.terminalReply = botCheckReply;
          turn.botCheckHandoff = true;
          openedCheck = name == "pages__webpane_open" || !savedPage.empty();
        }
      }
    };
    // The page can change its tools while the model writes, or with the call
    // before this one. The person is asked only about the tool the model read.
    // Empty if it's still that one. Otherwise what the model is told.
    const auto changedSince = [&]() -> string {
      if (browserApprovals || !siteTool(name))
        return "";
      try {
        turn.catalog = tools(turn);
      } catch (...) {
        // Ending the turn here would lose what was already done in it.
        require(!turn.stopped);
        return "The page's tools couldn't be checked, so this wasn't used.";
      }
      // Only what the model was given: a page may say the rest anew each time.
      const auto in = [&](const json &list) {
        const auto it = find_if(list.begin(), list.end(),
                                [&](auto &t) { return t.at("name") == name; });
        return it == list.end()
                   ? json()
                   : json{it->value("description", json()),
                          it->value("inputSchema", json()), savedTool(*it)};
      };
      const json now = in(turn.catalog);
      if (!indexed.is_null())
        return !now.is_null() && now.at(2) == indexed && indexed.at("origin") == "https://" + turn.listedAddress
                   ? "" : "The saved tool changed or is no longer available.";
      // Two sites can give a tool the same name and words. It's used only on
      // the host that was open when the model was asked.
      return now.is_null() || now != in(turn.shown) ||
                     (turn.listedAddress != turn.shownAddress &&
                      !name.starts_with("pages__linked__"))
                 ? "The page changed its tools, so this wasn't used. Look at "
                   "the tools it has now."
                 : "";
    };
    if (queued) {
      sentBack = true;
      text = *queued;
    } else if (siteSearch && args.at("search").get<string>().size() > kLongestSiteSearch) {
      // Words to look for, never a passage or what they wrote.
      sentBack = true;
      text = "Too much to search for. Give only the few words to look for.";
    } else if (const string why = chat.denied ? "" : refusal(turn, name, args);
               !why.empty()) {
      sentBack = true;
      text = why;
      if (why == disclosureRefusal && name == "pages__webpane_open" &&
          args.size() == 1 && args.contains("url") && args.at("url").is_string() &&
          turn.visitSites.contains(siteOrigin(args.at("url"))))
        text += visitHint(turn.shown);
      turn.siteTrace.reset();
      if (turn.localTurn && siteTool(name) && why == disclosureRefusal) {
        turn.siteFailed = true;
        turn.terminalReply = "Stopped.";
      }
    } else if (!chat.denied && browserClient && !browserApprovals &&
               name == kSearchTool && !validSearch(args)) {
      sentBack = failed = true;
      text = "Give only a nonempty query string to search for.";
    } else if (!turn.chat->denied && turn.localTurn && canLookUp(turn) &&
               !turn.sentBackPoint &&
               name == "pages__webpane_point" && args.contains("text") &&
               args.at("text").is_string() &&
               args.at("text").get<string>().size() > kLongPassage) {
      // Before asking permission, since this call is never made.
      // A small model that points at a whole timetable also answers from the
      // wrong line of it.
      turn.sentBackPoint = sentBack = true;
      text = "Too much to point at. Point at only the line that answers the "
             "question. Say nothing else yet.";
    } else if (!chat.denied && browserClient && !browserApprovals &&
               (name == "pages__webpane_act" ||
                name == "pages__set_site_level")) {
      const auto result = name == "pages__webpane_act"
                              ? actOnPage(turn, call, args, permissionOutcome, link)
                              : setSiteLevel(turn, call, args,
                                             permissionOutcome);
      text = result.text;
      failed = result.failed;
      unmade = result.unmade;
      if (turn.localTurn)
        turn.terminalReply = result.reply;
      if (!permissionOutcome.empty() && permissionOutcome != "allowed")
        chat.denied = true;
      if (result.level)
        done["_meta"]["skink"]["level"] = {
            {"origin", result.level->first},
            {"level", levelName(result.level->second)}};
      // Keep deferred steps through the final page-use check too. A later
      // dispatch clears this, and without a hand-back it isn't shown.
      const bool stoppedLater = turn.stoppedAsking && !result.leftOn.empty();
      chat.leftNotice.remember(result.leftNotice, turn.stopped && !stoppedLater);
      // The person can take the page before even the first target check.
      const bool taken = name == "pages__webpane_act" && !chat.denied &&
                         !turn.stopped && pageUsed(turn, /* reporting */ true);
      const auto leave = [&] {
        leavePage(turn, name, json::object(), siteOf(result.leftOn),
                  result.leftSteps,
                  toolPage(result.leftOn.substr(result.leftOn.find("://") + 3)));
      };
      if ((taken || stoppedLater) && !result.leftOn.empty()) {
        left = taken; // Stop isn't a takeover; keep the step report as it was.
        leave();
      } else if (turn.returning && !chat.denied && !result.leftOn.empty() &&
                 !turn.takingUp.is_object() && !chat.leftUndone.is_object()) {
        // A step before these consumed the offer. They're what's left to take
        // up now, if Stop comes before the model proposes them again, or came
        // during the check above.
        leave();
        turn.takingUp = exchange(chat.leftUndone, json());
        turn.leftNote.clear();
      }
      if (taken) {
        turn.takePage();
        turn.leftOnly = true;
        turn.unpointedRead = false;
        turn.terminalReply = result.reply;
        if (!left && result.reply.empty())
          turn.leftNote = "Skink left " +
              (openSite(turn).empty() ? "this page" : openSite(turn)) + " to you.";
      }
      noteCheck(result.seen);
    } else if (const string why = chat.denied ? "" : changedSince();
               !why.empty()) {
      text = why;
    } else if (const string why = control && !chat.denied ? controlRefusal(turn) : "";
               !why.empty()) {
      text = why;
    } else if (turn.chat->denied || denied()) {
      turn.chat->denied = true;
      text = turn.replied ? repliedInstead(turn, "use " + name.substr(7))
                          : notAllowed(turn.unanswered);
    } else if (turn.pageTaken && siteTool(name) && permissionOutcome == "allowed") {
      left = true;
      text = kLeftToThem;
      leavePage(turn, name, args, openSite(turn), name + " with " + args.dump());
    } else if (const auto agreed = call.value("/_meta/skink/savedTool"_json_pointer, json());
               !agreed.is_null() && !savedToolStands(turn, agreed)) {
      text = "This tool was changed or forgotten, or Skink may no longer act here, so it "
             "wasn't used.";
    } else {
      if (name == "pages__webpane_act")
        noteTypedIntoPage(turn, args);
      json r, saved;
      string shown; // the tool, in the note of what was done
      called = true;
      // The person may have set up a search in the UI since the last list.
      // It wins, so the query mustn't go anywhere else.
      if (turn.ownSearch && name == kSearchTool)
        turn.catalog = tools(turn);
      if (turn.ownSearch && name == kSearchTool) {
        const auto found = searchWeb(args, turn.stopped);
        r = {{"isError", found.failed},
             {"content", {{{"type", "text"}, {"text", found.text}}}}};
      } else if (turn.guideReadable && name == kGuideRead) {
        const auto part = readGuide(turn, args);
        r = {{"isError", part.empty()},
             {"content", {{{"type", "text"},
                           {"text", part.empty() ? "The site's guide has no such part." : part}}}}};
      } else {
        ran = true;
        // Said before it's sent: a stop can come before the answer does.
        static const set<string> looking = {
            kSearchTool, "pages__webpane_open", "pages__webpane_read",
            "pages__webpane_snapshot", "pages__webpane_point"};
        does = !looking.contains(name);
        // The model reads the note as Skink's, and a page names its own tools.
        // So the name is in quotes, as a button's is, and only if it's plain.
        static const regex plain("pages__[A-Za-z0-9_-]{1,64}");
        shown = regex_match(name, plain) ? "\u201c" + name.substr(7) + "\u201d"
                                         : "a page's own tool";
        if (does)
          turn.done.push_back("Tried to use " + shown);
        // It may have worked even if the turn is stopped before saying so.
        if (siteTool(name))
          for (json *step : {&turn.takingUp, &turn.chat->leftUndone})
            // Its own step, or a press put off: the tool may do that too.
            if (step->is_object() && (step->at("name") == name ||
                                      step->at("name") == "pages__webpane_act"))
              *step = unnamed(*step);
        json asked = {{"name", name.substr(7)}, {"arguments", args}};
        if (!expectedEffect.empty())
          asked["_meta"]["skink"]["expectedEffect"] = expectedEffect;
        // The window opens a local address only if the person typed it.
        if (name == "pages__webpane_open" && args.contains("url") &&
            args.at("url").is_string() &&
            placeTyped(chat.typedPlaces, args.at("url")))
          asked["_meta"]["skink"]["typed"] = true;
        // Then the window gives the whole of a long page: see toolContext(),
        // which cuts it for the local model only.
        if (name == "pages__webpane_snapshot" && !turn.localTurn)
          asked["_meta"]["skink"]["online"] = true;
        // The window plays nothing without this, so an agent that doesn't ask
        // can't start anything.
        if (startsPlaying)
          asked["_meta"]["skink"]["approved"] = true;
        if (const auto it = find_if(turn.catalog.begin(), turn.catalog.end(),
                                    [&](auto &t) { return t.at("name") == name; });
            it != turn.catalog.end())
          saved = savedTool(*it);
        if (!saved.is_null())
          asked["_meta"]["skink"]["savedTool"] = saved;
        if (does)
          logPageAction(turn, key, turn.done.back(), true);
        try {
          r = mcp(turn, "tools/call", asked);
        } catch (const NotSent &) {
          if (does) {
            logPageAction(turn, key, "", false);
            turn.done.pop_back();
          }
          throw;
        }
      }
      failed = r.value("isError", false);
      // A site's text or structuredContent cannot attest to a browser
      // observation. Missing evidence (including an older host) is unknown.
      if (!failed && browserClient && siteTool(name) && !name.starts_with("pages__linked__")) {
        const auto meta = r.find("_meta");
        const json skink = meta != r.end() && meta->is_object()
                               ? meta->value("skink", json()) : json();
        if (!expectedEffect.empty()) {
          const auto wanted = expectedEffect == "mediaStart" ? "mediaStarted" : expectedEffect;
          if (wanted == "unknown" || !skink.is_object() ||
              skink.value("observedEffect", json()) != wanted) {
            turn.siteFailed = true;
            turn.terminalReply = kUnconfirmed;
          }
        }
        // This one fact comes from the browser, never the site result. It
        // describes a transition, not its cause or whether sound was audible.
        if (skink.contains("playbackStarted")) {
          const auto &started = skink.at("playbackStarted");
          playback = !started.is_boolean()
              ? "\n[Skink could not check whether audio or video playback started.]"
              : started.get<bool>()
                    ? "\n[Skink observed audio or video playback starting.]"
                    : "\n[Skink did not observe audio or video playback starting.]";
        }
      }
      // Only the tool's own fault counts, which the window says. A page that
      // moved on, or was in use, says nothing about the tool.
      if (!saved.is_null()) {
        const auto said = r.value("structuredContent", json::object());
        if (!failed || (said.is_object() && said.value("skink", json()) == "saved_tool_failed"))
          siteGuides.toolRan(saved.at("origin"), saved.at("name"), saved.at("revision"), !failed);
      }
      if (does)
        turn.done.back() = "Used " + shown +
                           (failed ? ", which answered with an error" : "");
      // The model reads text. Other blocks belong to the page or its frame.
      for (auto &part : r.at("content"))
        if (part.is_object() && part.contains("type") && part.at("type") == "text")
          text += part.at("text").get<string>();
      if (turn.siteTrace && !failed) {
        const auto site = resultSite(name, text);
        // The words in the page's own menus. Compared in memory only: never
        // shown to the AI, logged or saved.
        const json menus = r.value("/_meta/skink/navigation"_json_pointer, json());
        if (menus.is_string() && menus.get_ref<const string &>().size() <= 32000)
          turn.siteTrace->publish(site, menus);
      }
      // Said by the browser beside the text, where a page can't put it.
      kept = !failed && name == "pages__webpane_close" &&
             r.contains("structuredContent") &&
             r.at("structuredContent").is_object() &&
             r.at("structuredContent").value("skink", json()) == "page_kept";
      if (kept) {
        turn.keptOpen = true;
        text = keptMessage;
      }
      const bool inUse = failed && !browserApprovals &&
                         r.contains("structuredContent") &&
                         r.at("structuredContent").is_object() &&
                         r.at("structuredContent").value("skink", json()) == "page_in_use";
      left = inUse && (name == "pages__webpane_open" ||
                       name == "pages__webpane_point" || siteTool(name));
      // A control isn't a step to hand back: what they said aloud was for the
      // page as it was.
      if (inUse && control)
        turn.takePage();
      // The old window asks after dispatch. Match its exact No/Talk replies
      // on its gated built-ins only, never errors from a page's own tool.
      const bool talk = text == "The user wants to talk this over first. Nothing was done. "
                                "Ask them what they'd like changed, then propose again.";
      const bool declined = browserApprovals && failed &&
          (name == "pages__webpane_act" || name == "pages__set_site_level" ||
           name == "pages__webpane_tool_run") &&
          (text == "The user said no. Nothing was done." || talk);
      if (declined) {
        chat.denied = true;
        if (does)
          turn.done.pop_back();
        turn.terminalReply = talk && !turn.hadTool && turn.done.empty()
            ? "Nothing was done. What would you like changed?"
            : "Stopped.";
      }
      if (does)
        logPageAction(turn, key, left || declined ? "" : turn.done.back(), false);
      if (!failed && name == "pages__webpane_open") {
        if (!turn.requestedAddress.empty() && args.contains("url") &&
            args.at("url").is_string() &&
            withRootPath(args.at("url")) == turn.requestedAddress) {
          // A closed page may be needed after all, but only once.
          if (turn.retry && turn.openedRequest)
            turn.keepPage = true;
          turn.openedRequest = true;
        }
        if (turn.takingUp.is_object() && turn.takingUp.at("name") == name &&
            turn.takingUp.at("arguments") == args)
          turn.takingUp = unnamed(turn.takingUp);
        const auto &undone = turn.chat->leftUndone;
        if (undone.is_object() && undone.at("name") == name &&
            undone.at("arguments") == args) {
          turn.leftNote.clear();
          turn.chat->leftUndone = nullptr;
        }
      }
      if (left) {
        if (does)
          turn.done.pop_back(); // the window never sent it
        turn.takePage();
        if (name != "pages__webpane_point") {
          // A site tool's name only has a mangled form of its site.
          const json from = r.at("structuredContent").value("site", json());
          const string on = siteTool(name) && from.is_string()
                                ? siteOf(from.get<string>())
                                : site;
          leavePage(turn, name, args, on, name + " with " + args.dump());
        }
        if (turn.localTurn)
          text = kLeftToThem;
      }
      // Only the browser's own words for this one call, equal to its own
      // "text" argument; site and anything else it sends is ignored here.
      if (!failed && name == "pages__webpane_point" &&
          r.contains("structuredContent") && r.at("structuredContent").is_object()) {
        const auto &sc = r.at("structuredContent");
        if (sc.contains("passage") && sc.at("passage").is_object()) {
          const auto &raw = sc.at("passage");
          if (raw.contains("text") && raw.at("text").is_string() &&
              args.contains("text") && args.at("text").is_string() &&
              raw.at("text").get<string>() == args.at("text").get<string>()) {
            json candidate = {{"text", raw.at("text")}};
            if (raw.contains("url") && raw.at("url").is_string())
              candidate["url"] = raw.at("url");
            if (auto sanitized = passage::sanitize(candidate))
              capturedPassage = *sanitized;
          }
        }
      }
      // The saved code's result is untrusted. Only the new browser host can
      // report which page actually opened, outside the tool's text.
      const json savedPage = !saved.is_null() && browserClient && !browserApprovals
          ? r.value("/_meta/skink/savedToolPage"_json_pointer, json()) : json();
      noteCheck(text, savedPage.is_object() ? savedPage.dump() : "");
      // Only the browser's tool list can route a frame, never a result.
      const auto it = find_if(turn.catalog.begin(), turn.catalog.end(),
                              [&](auto &t) { return t.at("name") == name; });
      const auto route = it == turn.catalog.end() ? nullopt : frameRoute(*it);
      if (!failed && name.starts_with("pages__linked__") && route &&
          !route->resourceUri.empty()) {
        done["_meta"] = {{"goose",
                          {{"mcpApp",
                            {{"resourceUri", route->resourceUri},
                             {"extensionName", route->extension},
                             {"toolName", name.substr(15)},
                             {"toolNameIsActual", true}}}}}};
        if (r.contains("structuredContent") &&
            r.at("structuredContent").is_object())
          done["rawOutput"] = r.at("structuredContent");
      }
    }
  } catch (...) {
    // Only a call that itself failed names its tool in a later failure
    // note. A successful call earlier in the same turn must never be
    // blamed for an unrelated failure that comes after it.
    turn.lastToolName = name;
    json failedUpdate = {{"toolCallId", key}, {"status", "failed"}};
    if (!permissionOutcome.empty())
      failedUpdate["_meta"]["skink"]["permission"] = permissionOutcome;
    if (!turn.stepLines.empty())
      failedUpdate["_meta"]["skink"]["steps"] = turn.stepLines;
    describe(failedUpdate, "failed");
    {
      lock_guard<mutex> stream(taskStream);
      if (chat.task.isOpen())
        chat.task.toolStatus(key, "failed");
      update(turn.sid, "tool_call_update", failedUpdate);
    }
    throw;
  }
  if (failed || left || sentBack)
    turn.answerAt.reset();
  const char *outcome = failed ? "failed" : "completed";
  done["status"] = outcome;
  done["content"] = json::array(
      {{{"type", "content"}, {"content", {{"type", "text"}, {"text", text}}}}});
  if (!permissionOutcome.empty())
    done["_meta"]["skink"]["permission"] = permissionOutcome;
  if (!turn.stepLines.empty())
    done["_meta"]["skink"]["steps"] = turn.stepLines;
  if (!capturedPassage.is_null())
    done["_meta"]["skink"]["passage"] = capturedPassage;
  // Keep the HTTP failure on record without saying the page never opened.
  const bool pageChanged = readAfterCheck && failed && name == "pages__webpane_open";
  // Successful opens already say "Opened". Sample Stop once for live and replay.
  const bool showOpened = failed && openedCheck && !turn.stopped;
  const auto stepStatus = pageChanged ? "changed" : showOpened ? "completed" : outcome;
  describe(done, kept ? "kept" : left ? "left" : stepStatus);
  if (left) // not a failure, though its status says so: the window shows it
    done["_meta"]["skink"]["left"] = true;
  {
    lock_guard<mutex> stream(taskStream);
    try {
      if (chat.task.isOpen())
        chat.task.toolStatus(key, outcome, capturedPassage, left, kept,
                             pageChanged, showOpened);
    } catch (...) {
      // It's done, whether or not that could be saved.
    }
    update(turn.sid, "tool_call_update", done);
  }
  // A queued call cannot replace an earlier receipt or create a new one
  // for a tool that never ran. The old window reports lost site tools below.
  if (queued && !(turn.toolsLost && turn.terminalReply.empty() &&
                  browserApprovals && siteTool(name)))
    return text;
  if (readAfterCheck) {
    // The check no longer describes what's shown. A different title doesn't
    // tell us whether the new page loaded well; keep saved tool data anyway.
    return botCheckMovedOnReply(savedCheck ? text : "");
  }
  // A refused or unverified action is terminal. The local model may
  // otherwise announce success or repeat the action after cancellation.
  if (asksForPerson(turn.sid)) {
    // The reply is already set, or the model may look at the page again.
  } else if (left) {
    // Nothing failed, so there's nothing to try another way.
    turn.leftOnly = turn.leftOnly || turn.onlyOpening;
    turn.onlyOpening = false;
  } else if (browserApprovals && failed && siteTool(name)) {
    // A browser refusal must end the turn before another tool can retry it.
    turn.chat->denied = true;
    turn.terminalReply =
        "The site action did not complete. Check the page before trying again.";
  } else if (turn.localTurn && failed && !(control && chat.denied) &&
             (name == kControl ||
              name == "pages__browser_choose")) {
    turn.terminalReply =
        text.empty() ? "The browser could not complete that action." : text;
  } else if ((turn.localTurn || !expectedEffect.empty()) && siteTool(name) &&
             !turn.replied && turn.terminalReply.empty() && (ran || chat.denied)) {
    // The tool may have acted. Do not let a later call or the model
    // contradict a refusal or a failure, even on a truncated turn.
    if (ran)
      turn.didStep = true;
    if (failed || chat.denied) {
      turn.siteFailed = true;
      turn.terminalReply = chat.denied ? (turn.unanswered ? kNoAnswerReply : "Stopped.")
                                       : siteError(text);
    }
  }
  if (called && !failed && !left && !sentBack && !turn.stopped && !chat.denied) {
    // Only result data, before any of the agent's notes. This renews time to
    // answer, not a permission or a record that anything was done on a page.
    if (name == kSearchTool)
      turn.movedOn |= newSearchResult(text, turn.lookupAddresses);
    else if (name == "pages__webpane_read" || name == "pages__webpane_snapshot")
      turn.movedOn |= newPageRead(name, text, turn.lookupBodies);
  }
  if (!failed && !sentBack) {
    // A page that names thousands of sites mustn't crowd out what a search
    // finds later.
    constexpr size_t each = 1000, most = 20'000;
    if (name == kSearchTool || chat.seenSites.size() < most)
      noteSites(text, chat.seenSites, each);
  }
  // The site answered that it has no such page, so the guide may be out of
  // date: what they typed comes next. The window calls that a failure too. Any
  // other error may be a check for a person, and that page stays open for them.
  string typedInstead;
  if (fromGuide && !sentBack && !chat.denied && turn.terminalReply.empty() &&
      noSuchPage(text))
    for (const auto &typed : turn.typedNow)
      if (typedInstead.empty() && siteOf(typed) == siteOf(args.at("url")))
        typedInstead = typed;
  // They named this page, or the site a guide's page is on. Looking for
  // another could end on a site that only resembles it. Asked to look for it,
  // the next turn may.
  if (failed && !left && !sentBack && !chat.denied && turn.terminalReply.empty() &&
      typedInstead.empty() &&
      name == "pages__webpane_open" && turn.typedNow.size() == 1 &&
      (args.value("url", json()) == turn.typedNow.front() ||
       (fromGuide && siteOf(args.at("url")) == siteOf(turn.typedNow.front()))))
    turn.terminalReply = "That page didn't open.";
  if (siteToolsOnline(turn) && ran && siteTool(name) &&
      text.size() > kMostSiteResult) {
    size_t cut = kMostSiteResult;
    while (cut > 0 && (text[cut] & 0xC0) == 0x80) // mid UTF-8 sequence
      --cut;
    text = text.substr(0, cut) + "\n[The rest of the result is left out.]";
  }
  // It may have happened all the same.
  if (siteToolsOnline(turn) && failed && !left && ran && siteTool(name))
    text += "\nThat may or may not have worked. Check the page before trying "
            "again, and don't say it worked unless the page shows it.";
  // The site may have done what a deferred press was for. Keep the record
  // of skipped presses, but don't instruct the model to perform them now.
  if (ran && !left && siteTool(name))
    turn.undoneSteps.clear();
  if (turn.localTurn && ran && !failed) {
    // A site can answer before the next look, and a later lookup shouldn't
    // erase its confirmation. Bound both each excerpt and their total.
    if (!left && siteTool(name) &&
        (!turn.chat->pressedSince.empty() || !turn.changedNothing.empty()) &&
        turn.laterSiteResult.size() < 1200) {
      const auto excerpt = siteText(text, 300);
      if (!excerpt.empty())
        turn.laterSiteResult = siteText(turn.laterSiteResult + " " + excerpt, 1200);
    }
    if (name.starts_with("pages__linked__"))
      turn.remoteOnly = true;
    else if (name == "pages__webpane_open")
      turn.remoteOnly = false;
  }
  if (!failed && (name == "pages__webpane_read" ||
                  name == "pages__webpane_snapshot"))
    turn.unpointedRead = true;
  else if (!failed && (name == "pages__webpane_point" ||
                       name == "pages__webpane_open" ||
                       name == "pages__webpane_close"))
    turn.unpointedRead = false;
  if (turn.localTurn && failed && !left && turn.terminalReply.empty()) {
    const bool refused = turn.chat->denied;
    if (name == "pages__webpane_act" && !unmade && !asksForPerson(turn.sid)) {
      turn.terminalReply = "Skink couldn't tell whether that worked. Look at "
                           "the page before trying again.";
    } else if (name == "pages__webpane_open" && refused) {
      turn.terminalReply = "That page didn't open.";
    } else if (name == "pages__webpane_point" && !refused && !sentBack) {
      // The answer matters more than the highlight.
      text += "\nNothing is highlighted. Copy a shorter exact passage from "
              "what you read, or answer without pointing.";
    } else if (name == "pages__webpane_open") {
      if (++turn.failedOpens >= 3 || !canLookUp(turn))
        turn.terminalReply = turn.failedOpens > 1
                            ? "The last page didn't open either."
                            : "That page didn't open.";
      else if (!sentBack && typedInstead.empty())
        text += "\nThis page didn't open, and the user can't see it. If you "
                "are answering a question, open another search result or "
                "search again. If the user asked for this page itself, say "
                "it didn't open.";
    }
  }
  // An online model said two books weren't in a library's collection, and that
  // it had searched the catalog, when no page of that catalog had opened.
  if (!turn.localTurn && failed && ran && !left && !sentBack &&
      !turn.chat->denied && !asksForPerson(turn.sid) &&
      turn.terminalReply.empty() && typedInstead.empty() &&
      name == "pages__webpane_open")
    text += "\n\n[Skink's note, not the page's. This page didn't open, so it "
            "shows nothing either way. If it leaves something they asked "
            "unanswered, say the page didn't open and that this isn't known. "
            "Never say that something isn't there, or that a site was "
            "searched or checked, when its pages didn't open.]";
  // Said last, where a small model heeds it. Otherwise it sometimes recounts
  // its steps to the person instead of answering.
  if (turn.localTurn && canLookUp(turn) && name == "pages__webpane_point" &&
      !sentBack && !left &&
      !asksForPerson(turn.sid) && turn.terminalReply.empty() &&
      !turn.chat->denied)
    text += "\nNow reply to the user in one or two sentences: the answer, and "
            "briefly why. If people disagree on it, pick one side, say why, "
            "and say it's a matter of opinion. Don't mention the page, your "
            "tools or your steps.";
  // Said after that: before it, the model took a similar place for the one
  // that was named.
  if (turn.searched && name == "pages__webpane_point" && !failed)
    text += "\n" + turn.quotedQuestion +
            "If they named a place or a business, begin with who runs that "
            "site, by the name in the page's title, such as \"Oakdale Museum "
            "says\". If that's a different place or branch from the one they "
            "named, add \"That information wasn't found for\" and the place they named. "
            "If the page didn't say what they asked, or lists only other days, "
            "say you couldn't find out. If they asked about several things, "
            "name each one you couldn't find. Listed isn't available: give "
            "the status now.";
  // The very last words: these notes are in English, and so were the answers to
  // most questions that weren't.
  if (turn.localTurn && canLookUp(turn) && name == "pages__webpane_point" &&
      !sentBack && !asksForPerson(turn.sid) && turn.terminalReply.empty() &&
      !turn.chat->denied)
    text += string("\n") + kTheirLanguage;
  if (turn.localTurn && canLookUp(turn) && name == kSearchTool && !failed)
    turn.searched = true;
  if (name == kSearchTool && !failed)
    turn.searchText += text + "\n";
  if (!turn.quickControl.empty() && !failed && name == kControl &&
      args.contains("action") && args.at("action") == turn.quickControl &&
      text == "Completed " + turn.quickControl) {
    replace(turn.quickControl.begin(), turn.quickControl.end(), '_', ' ');
    turn.terminalReply = "Completed " + turn.quickControl + ".";
  }
  // Said by the agent, from what the browser reported: a model asked to open a
  // page has claimed it did when nothing opened.
  if (turn.onlyOpening && name == "pages__webpane_open" &&
      !turn.botCheckHandoff) {
    turn.onlyOpening = false;
    common_chat_msg result;
    result.tool_name = name;
    result.content = text;
    const auto body = json::parse(text, nullptr, false);
    const auto opened = noToolSummaryReply(result);
    if (turn.chat->denied)
      turn.terminalReply = turn.unanswered
                               ? "There was no answer, so Skink didn't open it."
                               : "Skink didn't open it.";
    else if (failed)
      turn.terminalReply = "That page didn't open.";
    else if (opened != kNothingToAdd)
      turn.terminalReply = opened;
    else if (!body.is_object() || !body.contains("title"))
      turn.terminalReply = "That page didn't open.";
    else if (const auto status = body.find("status");
             status != body.end() && status->is_number() &&
             status->get<double>() >= 400)
      turn.terminalReply =
          "That page opened, but the site answered with an error.";
    else // its host isn't plain enough to repeat
      turn.terminalReply = "Opened that page.";
  }
  const bool looked =
      name == "pages__webpane_read" || name == "pages__webpane_snapshot";
  if (turn.localTurn && turn.pageTaken && !failed && name == kSearchTool)
    turn.searchedWhileTaken = true;
  string context;
  if (turn.localTurn) {
    if (turn.siteFailed)
      context = turn.terminalReply;
    else if (ran && !failed && (siteTool(name) || name.starts_with("pages__linked__")))
      context = siteContext(name, text, playback);
    else
      context = toolContext(failed ? "" : name, text, turn.excerptQuestion);
    if (looked && !failed) {
      turn.hasRead = true;
      // Later it's part of a message, not a tool's result, so a page mustn't
      // be able to write what looks like one of Skink's own notes.
      string page = context;
      replace(page.begin(), page.end(), '[', '(');
      replace(page.begin(), page.end(), ']', ')');
      turn.readPages.push_back(std::move(page));
      // The oldest go first. One is 12 KB at most: see toolContext().
      if (turn.readPages.size() > 3)
        turn.readPages.erase(turn.readPages.begin());
    }
  }
  // Whether a guide's search worked is known now, whatever happens to the list.
  // One left to the person says nothing about it.
  if (siteGuidesOn() && called && !left && !turn.stopped &&
      name == "pages__webpane_open" &&
      args.contains("url") && args.at("url").is_string() &&
      !asksForPerson(turn.sid))
    siteGuides.checkSearch(args.at("url"), failed ? "" : openedPage(text));
  if (turn.siteTrace && !turn.stopped &&
      (name == "pages__webpane_open" || name == "pages__webpane_act")) {
    if (failed || sentBack || unmade)
      turn.siteTrace->failed.insert(name);
    else
      turn.siteTrace->failed.erase(name);
  }
  if (turn.siteTrace && !failed && !turn.stopped) {
    // A linked service can supply the answer. What's left isn't a set of steps
    // that another task can repeat. A site's own tool is there for that task too.
    if (name.starts_with("pages__linked__") || asksForPerson(turn.sid))
      turn.siteTrace.reset();
    else if (siteTool(name)) {
      // One Skink wrote isn't the site's, and its own list names it.
      if (call.value("/_meta/skink/savedTool"_json_pointer, json()).is_null())
        turn.siteTrace->tool(name);
    }
    else {
      if (name == "pages__webpane_open" && args.contains("url") && args.at("url").is_string())
        turn.siteTrace->asked.push_back(args.at("url"));
      turn.siteTrace->observe(name, text);
    }
  }
  if (const string lost = refreshTools(turn); !lost.empty())
    return (turn.localTurn ? context : text + playback) + lost;
  if (opening && ran && !failed && !left && name == "pages__webpane_open")
    *opening = {siteOrigin(openedPage(text)), permissionOutcome == "allowed"};
  // An internal open doesn't return its page notes to the model.
  string known = opening || failed || !turn.terminalReply.empty()
                     ? ""
                     : siteNotes(turn, name, text);
  offerGuide(turn, known);
  if (!failed && !turn.undoneSteps.empty() &&
      (name == "pages__webpane_read" || name == "pages__webpane_snapshot"))
    known += "\n\n[Skink's note, not the page's. Still not done: " +
             siteText(turn.undoneSteps, 600) +
             ". Do it now if the user still wants it. Otherwise say that it "
             "isn't done.]";
  // The window's own words: see SkinkOutline.sys.mjs. A page that has them too
  // only makes this less sure.
  const bool snapshot = name == "pages__webpane_snapshot";
  const auto says = [&](const char *words) {
    return text.find(words) != string::npos;
  };
  const bool partial =
      snapshot && (says("The outline is too long to show at once") ||
                   says("of your last outline. The page may have changed") ||
                   says("[This outline is incomplete: "));
  if (!failed && turn.wantsDone && !turn.didStep && !turn.siteSearched &&
      snapshot && !partial)
    known += "\n\n[Skink's note, not the page's. The user asked for something to "
             "be done here, and nothing is done yet. If something above does "
             "it, use it now with webpane_act and its ref. If nothing does, "
             "tell them it isn't on this page.]";
  if (!failed && name == "pages__webpane_open") {
    // The window's own words, in a field no page can write. It says something
    // else there when the page had no search it could use.
    if (siteSearch && called && !left) {
      const json opened = json::parse(text, nullptr, false);
      if (opened.is_object() && opened.contains("note") &&
          opened.at("note").is_string() &&
          opened.at("note").get<string>().starts_with(
              "This is where the site's own search led."))
        turn.siteSearched = true;
    }
    turn.chat->look = {}; // another page now
    turn.chat->pressedSince.clear();
    turn.changedNothing.clear();
    turn.heldBack.clear(); // the answer is about this page
    turn.unseenStep = false;
  }
  // Only a look at the whole page shows whether a press changed it. A long page
  // comes as a list of its parts, the same before and after a press that
  // worked, and one part doesn't show the others. Nor does the page's text show
  // its buttons.
  if (snapshot || name == "pages__webpane_act" || name == "pages__webpane_open" ||
      name == "pages__webpane_close")
    turn.linkOutline.clear();
  if (snapshot && !failed && turn.terminalReply.empty()) {
    if (!turn.visitSites.empty())
      turn.linkOutline = text;
    const string plain = partial ? "" : regex_replace(text, outlineRefs, "");
    const pair now{plain.size(), hash<string>{}(plain)};
    auto &pressed = turn.chat->pressedSince;
    if (partial || turn.chat->look != now) {
      turn.changedNothing.clear(); // it can have taken a while
    } else if (!pressed.empty()) {
      if (turn.localTurn)
        turn.changedNothing = pressed;
      known += "\n\n[Skink's note, not the page's. The page looks exactly as it "
               "did before " + noteText(pressed) + " was pressed. So nothing shows that it "
               "worked. Tell the user you tried it and nothing on the page "
               "changed. Never say that it worked.]";
    }
    pressed.clear();
    turn.unseenStep = false;
    turn.chat->look = partial ? pair<size_t, size_t>{} : now;
  }
  if (!typedInstead.empty() && turn.terminalReply.empty())
    known = "\n\n[Skink's note, not the page's. That search didn't work, so the "
            "saved notes may be out of date. Open " + typedInstead + " instead.]";
  if (!turn.localTurn) {
    if (name == "pages__webpane_open" && !known.empty() && typedInstead.empty())
      turn.guideSuffixes.push_back(known);
    return text + playback + known;
  }
  // The page's own tools arrive with it. Told to read the page, the model read
  // an order form instead of using the form's own lookup. Told only to use its
  // tools, it put a lamp in the cart when asked the price.
  if (canLookUp(turn) && !failed && turn.terminalReply.empty() &&
      name == "pages__webpane_open" &&
      any_of(turn.catalog.begin(), turn.catalog.end(), [](const auto &t) {
        return siteTool(t.at("name").template get<string>());
      }))
    context += "\n\n[Skink's note, not the page's. If the user asked about "
               "something that isn't written on the page, such as their own "
               "order, and one of the page's own tools looks it up, use that "
               "tool. Otherwise read the page. Never change anything they "
               "didn't ask to change.]";
  // Added after a long page is cut to fit, so it's never what's cut.
  if (!failed && turn.terminalReply.empty()) {
    if (turn.pageTaken && (looked || name == kSearchTool))
      context += "\n\n[Skink's note, not the page's. " + turn.quotedQuestion +
                 "Answer now from what you've read. You can't open more pages "
                 "yet. If something they asked is on a page you haven't "
                 "opened, say you haven't checked it yet. It isn't missing, so "
                 "never say it wasn't found.]";
    else if (turn.searched && looked)
      context += checkPage(turn.quotedQuestion);
    // The local model otherwise stops at "the page doesn't say". Only on
    // an initial read, never after navigating, searching or taking action.
    else if (name == "pages__webpane_read" && !turn.hadTool &&
             !turn.openPageHost.empty() && turn.typedNow.empty() &&
             !turn.quotedQuestion.empty() && !chat.denied && canLookUp(turn))
      context += "\n\n[Skink's note, not the page's. " + turn.quotedQuestion +
                 "If neither this page nor what you remember answers a public "
                 "question, call pages__web_search, leaving out anything personal.]";
  }
  // Beside the page too, and last: some answers come before anything is pointed
  // at.
  if (canLookUp(turn) && looked && !failed && turn.terminalReply.empty())
    context += string("\n\n[Skink's note, not the page's. ") + kTheirLanguage + "]";
  return context + known;
}
pair<string, string> Session::endpoint(const json &server) {
  require(server.at("name") == "pages");
  string url = server.at("url");
  require(regex_match(url, regex(R"(http://127\.0\.0\.1:[0-9]{1,5}/mcp)")));
  auto headers = server.at("headers");
  require(headers.size() == 1 && headers.at(0).at("name") == "Authorization");
  string auth = headers.at(0).at("value");
  require(auth.starts_with("Bearer ") &&
          auth.find_first_of("\r\n") == string::npos);
  return {url, auth};
}
