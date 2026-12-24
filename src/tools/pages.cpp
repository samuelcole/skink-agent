#include "agent/check.h"
#include "agent/session.h"
#include "bot_check.h"
#include "disclosure.h"
#include "net/http.h"
#include "tool_context.h"
#include "providers/completion.h"
#include "tools/lookup.h"
#include "tools/passage.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <regex>
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;
constexpr size_t kLongPassage = 120;
constexpr size_t kOpenPageTextLimit = 100;
const string searchName = "pages__tale_fyi_page__search_tales";
// What one page's own tools may add to each request to an online model.
constexpr size_t kMostSiteTools = 32, kMostSiteToolBytes = 16'000;
// Services refuse a whole request over one longer or repeated name.
constexpr size_t kLongestToolName = 64;
const string siteWords = "The site's words, not Skink's: ";
// What one of them may answer to an online model, which keeps the whole answer
// for the rest of the chat. As much as reading a page gives.
constexpr size_t kMostSiteResult = 30'000;
namespace {
// Copying or writing out JSON recurses, so a page could nest its schema until
// the agent runs out of stack. Look before doing either.
bool shallow(const json &value, int left = 32) {
  if (!value.is_structured())
    return true;
  return left > 0 && all_of(value.begin(), value.end(), [&](const auto &part) {
           return shallow(part, left - 1);
         });
}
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
// A page's host or title, written by the site. Strip the hint's own "["/"]"
// delimiters, straight and curly quotes (so a title can't close the quote
// hint() puts around it early and have the rest read as our own words),
// and every control character, collapse whitespace, and cap the length so
// a long one can't crowd the rest of the hint out. Never treated as
// instructions: hint() only names it as a fact beside the page, inside the
// "site's own words" note.
string siteText(const string &text, size_t limit) {
  static const char *curlyQuotes[] = {"\xE2\x80\x98", "\xE2\x80\x99",
                                       "\xE2\x80\x9C", "\xE2\x80\x9D"};
  string withoutCurly = text;
  for (const char *quote : curlyQuotes) {
    for (size_t pos; (pos = withoutCurly.find(quote)) != string::npos;)
      withoutCurly.erase(pos, strlen(quote));
  }
  string stripped;
  stripped.reserve(min(withoutCurly.size(), limit));
  bool space = true;
  for (unsigned char c : withoutCurly) {
    if (c == '[' || c == ']' || c == '"')
      continue;
    char out = (c < 0x20 || c == 0x7F) ? ' ' : static_cast<char>(c);
    if (out == ' ') {
      if (space)
        continue;
      space = true;
    } else {
      space = false;
    }
    stripped += out;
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
json Session::mcp(string method, json params) {
  const auto &[pageUrl, pageAuth] = live.at(sid).endpoint;
  string key = "page-" + to_string(++serial);
  try {
    auto reply = json::parse(postJson(pageUrl, pageAuth,
                                      {{"jsonrpc", "2.0"},
                                       {"id", key},
                                       {"method", method},
                                       {"params", params}},
                                      &stopped));
    require(reply.at("id") == key);
    return std::move(reply.at("result")); // never copied: see shallow()
  } catch (...) {
    if (method == "tools/call")
      postJson(pageUrl, pageAuth,
               {{"jsonrpc", "2.0"},
                {"method", "notifications/cancelled"},
                {"params", {{"requestId", key}}}},
               nullptr);
    throw;
  }
}
bool Session::siteTool(const string &name) {
  static const regex page("pages__[a-zA-Z0-9_-]+_page__[a-zA-Z0-9_-]+");
  return regex_match(name, page);
}
json Session::tools() {
  json list = json::array();
  ownSearch = false;
  openPageHost.clear();
  openPageTitle.clear();
  if (live.at(sid).endpoint.first.empty())
    return list;
  auto reply = mcp("tools/list", json::object());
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
    openPageHost = siteText(host, kOpenPageTextLimit);
    openPageTitle = siteText(asString(openPage, "title"), kOpenPageTextLimit);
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
                         schema->dump().size();
    if (siteTools == kMostSiteTools ||
        bytes > kMostSiteToolBytes - siteToolBytes)
      return false;
    ++siteTools;
    siteToolBytes += bytes;
    return true;
  };
  for (auto &t : available) {
    auto name = "pages__" + t.at("name").get<string>();
    if (!shallow(t))
      continue;
    if (name == "pages__webpane_open" || name == "pages__webpane_read" ||
        name == "pages__webpane_snapshot" || name == "pages__webpane_act" ||
        name == "pages__set_site_level" || name == "pages__webpane_point" ||
        name == "pages__webpane_close" || name == "pages__web_search" ||
        name == "pages__webpane_tool_save" ||
        name == "pages__webpane_tool_list" ||
        name == "pages__webpane_tool_run" ||
        name.starts_with("pages__linked__") ||
        (siteToolsOnline() ? siteTool(name) && fits(name, t)
                           : name == searchName) ||
        (localTurn && (siteTool(name) || name == "pages__browser_control" ||
                        name == "pages__browser_choose"))) {
      t["name"] = name;
      list.push_back(t);
    }
  }
  const auto offers = [&](const char *name) {
    return any_of(list.begin(), list.end(),
                  [&](const auto &t) { return t.at("name") == name; });
  };
  // A UI that can show pages but brings no search gets the agent's own.
  if (searches() && offers("pages__webpane_open") && !offers(kSearchTool)) {
    list.push_back(searchTool());
    ownSearch = true;
  }
  return list;
}
string Session::approve(json tool) {
  unique_lock lock(approval);
  pending = "approval-" + TaskLog::mintIdentifier();
  decision.reset();
  json options = json::array(
      {{{"optionId", "allow"}, {"name", "Allow once"}, {"kind", "allow_once"}},
       {{"optionId", "deny"}, {"name", "Deny"}, {"kind", "reject_once"}}});
  string toolCallId = tool.value("toolCallId", ""), title = tool.value("title", "");
  json message = {{"method", "session/request_permission"},
                  {"id", pending},
                  {"params", {{"sessionId", sid},
                              {"toolCall", tool},
                              {"options", options}}}};
  {
    lock_guard<mutex> guard(pendingPermissionGuard);
    pendingPermission = PendingPermission{pending, toolCallId, title, message};
  }
  auto &chat = live.at(sid);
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
    if (!stopped) {
      if (chat.task.isOpen()) {
        chat.task.permissionOpen(pending, toolCallId);
        opened = true;
        sendTask(sid, "waiting", nullopt,
                json{{"requestId", pending}, {"toolCallId", toolCallId}, {"title", title}});
      }
      send(message);
      // Only now has the request line actually been written: a peek must
      // never re-send it before this point.
      lock_guard<mutex> guard(pendingPermissionGuard);
      if (pendingPermission) {
        pendingPermission->sent = true;
        pendingPermission->deadline = chrono::steady_clock::now() + permissionTimeout();
      }
    }
  }
  changed.wait_for(lock, permissionTimeout(),
                   [this] { return stopped || decision.has_value(); });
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
    if (pendingPermission && !pendingPermission->resolved && !stopped &&
        !decision.has_value())
      pendingPermission->resolved = true;
  }
  // Test-only: widens the window between the wait above returning
  // and pending/resolved being fully torn down below, so a test can land
  // a peek deterministically inside it, including the timeout path.
  testGate("SKINK_TEST_GATE_APPROVE");
  string requestId = pending;
  bool allowed = !stopped && decision.value_or(false);
  string outcome = stopped                ? "cancelled"
                   : decision.has_value() ? (allowed ? "allowed" : "denied")
                                           : "expired";
  pending.clear();
  {
    // Covers a genuine timeout (nothing else has set resolved yet): the
    // answer handler and stop() already set it themselves, synchronously,
    // the instant they decide the outcome, so a peek racing the woken-up
    // worker here can never see "sent but not yet resolved" and re-send
    // an already-decided permission.
    lock_guard<mutex> guard(pendingPermissionGuard);
    if (pendingPermission)
      pendingPermission->resolved = true;
    pendingPermission.reset();
  }
  if (opened && chat.task.isOpen()) {
    lock_guard<mutex> stream(taskStream);
    chat.task.permissionClose(requestId, outcome);
    sendTask(sid, "running");
  }
  return outcome;
}
struct Session::Page : Tool {
  json def;
  Session &session;
  Page(Session &session, json t) : def(std::move(t)), session(session) {}
  string get_name() const override { return def.at("name"); }
  common_chat_tool get_definition() const override {
    // Page text is marked as the site's too. The small local model used the
    // tools as well with this as without.
    const bool marked = session.searches() && siteTool(get_name());
    return {get_name(),
            (marked ? siteWords : "") + def.value("description", ""),
            def.at("inputSchema").dump()};
  }

  string execute(const json &args) override {
    return session.execute(get_name(), args);
  }
};
unique_ptr<Tool> Session::page(json definition) {
  return make_unique<Page>(*this, std::move(definition));
}
void Session::noteRecalled(const vector<string> &texts) {
  // Enough for a long chat: about a hundred recalls.
  constexpr size_t most = 2000;
  auto &kept = live.at(sid).recalledTexts;
  for (const auto &text : texts)
    if (find(kept.begin(), kept.end(), text) == kept.end())
      kept.push_back(text);
  if (kept.size() > most)
    kept.erase(kept.begin(), kept.end() - most);
}
void Session::noteUserWords(const string &visible, bool typed) {
  constexpr size_t most = 200;
  lock_guard<mutex> guard(userWordsGuard);
  auto &words = userWords[sid];
  words.terms.hear(visible);
  if (!typed)
    return;
  words.messages.push_back(visible);
  if (words.messages.size() > most)
    words.messages.erase(words.messages.begin());
}
void Session::noteTypedIntoPage(const json &args) {
  const auto actions = args.find("actions");
  if (actions == args.end() || !actions->is_array())
    return;
  lock_guard<mutex> guard(userWordsGuard);
  for (const auto &action : *actions)
    if (action.is_object() && action.contains("text") &&
        action.at("text").is_string())
      userWords[sid].terms.type(action.at("text"));
}
string Session::refusal(const string &name, const json &args) {
  const auto &chat = live.at(sid);
  if (botChecks.contains(sid) && actsOnPage(name))
    return botCheckRefusal;
  vector<string> typed;
  {
    lock_guard<mutex> guard(userWordsGuard);
    typed = userWords[sid].messages;
  }
  return disclosesMemory(outboundArguments(name, args, chat.recalledTexts),
                         chat.recalledTexts, typed)
             ? disclosureRefusal
             : "";
}
string Session::execute(const string &name, const json &given) {
  require(!stopped && given.is_object());
  json args = given;
  if (name == "pages__webpane_open" && args.contains("url") &&
      args.at("url").is_string())
    args["url"] = fullAddress(args.at("url"));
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
  // What the person watching reads instead of the tool's name.
  const auto describe = [&](json &update, const char *status) {
    if (auto step = stepText(name, site, status); !step.empty())
      update["_meta"]["skink"]["step"] = step;
  };
  describe(call, "pending");
  auto &chat = live.at(sid);
  {
    // Logged before it's sent, both under one lock: see the text-chunk
    // lambda in turn.cpp for why. The live update keeps the call's full,
    // uncapped title and rawInput regardless of what the log itself caps
    // them to.
    lock_guard<mutex> stream(taskStream);
    if (chat.task.isOpen()) {
      chat.task.toolCall(key, name, "other", site);
      chat.task.toolStatus(key, "pending");
    }
    update("tool_call", call);
  }
  string text;
  bool failed = true, sentBack = false, redefined = false, ran = false;
  json done = {{"toolCallId", key}};
  json capturedPassage; // see tools/passage.h
  // Set only when a permission was actually asked for this call, so the
  // final tool_call_update (success, failure or the catch below) can carry
  // the same _meta.skink.permission a later replay computes from the log.
  string permissionOutcome;
  try {
    const auto denied = [&] {
      // The old UI guards what its own tools send. It never sees the agent's
      // search. The new one leaves asking to the agent, whoever searches.
      const bool disclosure =
          live.at(sid).recalled &&
          (!browserClient ||
           (name == kSearchTool && (ownSearch || !browserApprovals)));
      const auto ask = [&] {
        permissionOutcome = approve(call);
        return permissionOutcome == "allowed";
      };
      if (browserApprovals || !siteTool(name))
        return disclosure && !ask();
      const auto it = find_if(catalog.begin(), catalog.end(),
                              [&](auto &t) { return t.at("name") == name; });
      if (it == catalog.end())
        return true;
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
    // The page can change its tools while the model writes, or with the call
    // before this one. The person is asked only about the tool the model read.
    const auto changedSince = [&] {
      if (browserApprovals || !siteTool(name))
        return false;
      catalog = tools();
      // Only what the model was given: a page may say the rest anew each time.
      const auto in = [&](const json &list) {
        const auto it = find_if(list.begin(), list.end(),
                                [&](auto &t) { return t.at("name") == name; });
        return it == list.end()
                   ? json()
                   : json{it->value("description", json()),
                          it->value("inputSchema", json())};
      };
      const json now = in(catalog);
      return now.is_null() || now != in(shown);
    };
    if (!terminalReply.empty()) {
      text = terminalReply;
    } else if (const string why = chat.denied ? "" : refusal(name, args);
               !why.empty()) {
      // Nor is this one made, and no hint should suggest a way around it.
      sentBack = true;
      text = why;
    } else if (!live.at(sid).denied && localTurn && canLookUp() &&
               !sentBackPoint &&
               name == "pages__webpane_point" && args.contains("text") &&
               args.at("text").is_string() &&
               args.at("text").get<string>().size() > kLongPassage) {
      // Before asking permission, since this call is never made.
      // A small model that points at a whole timetable also answers from the
      // wrong line of it.
      sentBackPoint = sentBack = true;
      text = "Too much to point at. Point at only the line that answers the "
             "question. Say nothing else yet.";
    } else if (!chat.denied && changedSince()) {
      redefined = true;
      text = "The page changed its tools, so this wasn't used. Look at the "
             "tools it has now.";
    } else if (live.at(sid).denied || denied()) {
      live.at(sid).denied = true;
      text = "Denied. Do not retry.";
    } else {
      if (name == "pages__webpane_act")
        noteTypedIntoPage(args);
      json r;
      // The person may have set up a search in the UI since the last list.
      // It wins, so the query mustn't go anywhere else.
      if (ownSearch && name == kSearchTool)
        catalog = tools();
      if (ownSearch && name == kSearchTool) {
        const auto found = searchWeb(args, stopped);
        r = {{"isError", found.failed},
             {"content", {{{"type", "text"}, {"text", found.text}}}}};
      } else {
        ran = true;
        r = mcp("tools/call", {{"name", name.substr(7)}, {"arguments", args}});
      }
      failed = r.value("isError", false);
      // The model reads text. Other blocks belong to the page or its frame.
      for (auto &part : r.at("content"))
        if (part.is_object() && part.contains("type") && part.at("type") == "text")
          text += part.at("text").get<string>();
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
      if (const auto check = showsBotCheck(name, text)) {
        if (!*check) {
          botChecks.erase(sid);
        } else {
          botChecks.insert(sid);
          // Only the person may pass it, so the turn ends here, and so does
          // any follow-up the client would send without them.
          chat.denied = true;
          terminalReply = botCheckReply;
        }
      }
      // Only the browser's tool list can route a frame, never a result.
      const auto it = find_if(catalog.begin(), catalog.end(),
                              [&](auto &t) { return t.at("name") == name; });
      const auto route = it == catalog.end() ? nullopt : frameRoute(*it);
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
    lastToolName = name;
    json failedUpdate = {{"toolCallId", key}, {"status", "failed"}};
    if (!permissionOutcome.empty())
      failedUpdate["_meta"]["skink"]["permission"] = permissionOutcome;
    describe(failedUpdate, "failed");
    {
      lock_guard<mutex> stream(taskStream);
      if (chat.task.isOpen())
        chat.task.toolStatus(key, "failed");
      update("tool_call_update", failedUpdate);
    }
    throw;
  }
  done["status"] = failed ? "failed" : "completed";
  done["content"] = json::array(
      {{{"type", "content"}, {"content", {{"type", "text"}, {"text", text}}}}});
  if (!permissionOutcome.empty())
    done["_meta"]["skink"]["permission"] = permissionOutcome;
  if (!capturedPassage.is_null())
    done["_meta"]["skink"]["passage"] = capturedPassage;
  describe(done, failed ? "failed" : "completed");
  {
    lock_guard<mutex> stream(taskStream);
    if (chat.task.isOpen())
      chat.task.toolStatus(key, failed ? "failed" : "completed", capturedPassage);
    update("tool_call_update", done);
  }
  // A refused or unverified action is terminal. The local model may
  // otherwise announce success or repeat the action after cancellation.
  if (botChecks.contains(sid)) {
    // The reply is already set, or the model may look at the page again.
  } else if (browserApprovals && failed && siteTool(name)) {
    // A browser refusal must end the turn before another tool can retry it.
    live.at(sid).denied = true;
    terminalReply =
        "The site action did not complete. Check the page before trying again.";
  } else if (localTurn && failed &&
             (name == "pages__browser_control" ||
              name == "pages__browser_choose")) {
    terminalReply =
        text.empty() ? "The browser could not complete that action." : text;
  } else if (localTurn && failed && !redefined &&
             (name.ends_with("_page__play") || name.ends_with("_page__pause") ||
              name.ends_with("_page__go_to"))) {
    terminalReply = text == "Stopped" ? "Stopped."
                                      : "I couldn't verify that action. "
                                        "Check the page before trying again.";
  }
  if (siteToolsOnline() && ran && siteTool(name) &&
      text.size() > kMostSiteResult) {
    size_t cut = kMostSiteResult;
    while (cut > 0 && (text[cut] & 0xC0) == 0x80) // mid UTF-8 sequence
      --cut;
    text = text.substr(0, cut) + "\n[The rest of the result is left out.]";
  }
  // It may have happened all the same.
  if (siteToolsOnline() && failed && ran && siteTool(name))
    text += "\nThat may or may not have worked. Check the page before trying "
            "again, and don't say it worked unless the page shows it.";
  if (localTurn)
    reader.observe(name, failed, text);
  if (!failed && (name == "pages__webpane_read" ||
                  name == "pages__webpane_snapshot"))
    unpointedRead = true;
  else if (!failed && (name == "pages__webpane_point" ||
                       name == "pages__webpane_open" ||
                       name == "pages__webpane_close"))
    unpointedRead = false;
  if (localTurn && failed && terminalReply.empty()) {
    const bool refused = live.at(sid).denied;
    if ((name == "pages__webpane_act" && !botChecks.contains(sid)) ||
        (name == "pages__webpane_open" && refused)) {
      terminalReply = "I couldn't verify that browser action. Check the page "
                      "before trying again.";
    } else if (name == "pages__webpane_point" && !refused && !sentBack) {
      // The answer matters more than the highlight.
      text += "\nNothing is highlighted. Copy a shorter exact passage from "
              "what you read, or answer without pointing.";
    } else if (name == "pages__webpane_open") {
      if (++failedOpens >= 3 || !canLookUp())
        terminalReply = failedOpens > 1
                            ? "I couldn't open any of the pages I tried."
                            : "I couldn't open that page.";
      else if (!sentBack)
        text += "\nThis page didn't open, and the user can't see it. If you "
                "are answering a question, open another search result or "
                "search again. If the user asked for this page itself, say "
                "it didn't open.";
    }
  }
  // Said last, where a small model heeds it. Otherwise it sometimes recounts
  // its steps to the person instead of answering.
  if (localTurn && canLookUp() && name == "pages__webpane_point" && !sentBack &&
      !botChecks.contains(sid) && terminalReply.empty() &&
      !live.at(sid).denied)
    text += "\nNow reply to the user in one or two sentences: the answer, and "
            "briefly why. If people disagree on it, pick one side, say why, "
            "and say it's a matter of opinion. Don't mention the page, your "
            "tools or your steps.";
  // Said after that: before it, the model took a similar place for the one
  // that was named.
  if (searched && name == "pages__webpane_point" && !failed)
    text += "\n" + quotedQuestion +
            "If they named a place or a business, begin with who runs that "
            "site, by the name in the page's title, such as \"Oakdale Museum "
            "says\". If that's a different place or branch from the one they "
            "named, add \"I couldn't find that for\" and the place they named. "
            "If the page didn't say what they asked, or lists only other days, "
            "say you couldn't find out. If they asked about several things, "
            "name each one you couldn't find. Listed isn't available: give "
            "the status now.";
  if (localTurn && canLookUp() && name == kSearchTool && !failed)
    searched = true;
  if (!quickControl.empty() && !failed && name == "pages__browser_control" &&
      args.contains("action") && args.at("action") == quickControl &&
      text == "Completed " + quickControl) {
    replace(quickControl.begin(), quickControl.end(), '_', ' ');
    terminalReply = "Completed " + quickControl + ".";
  }
  // Said by the agent, from what the browser reported: a model asked to open a
  // page has claimed it did when nothing opened.
  if (onlyOpening && name == "pages__webpane_open" &&
      terminalReply != botCheckReply) {
    onlyOpening = false;
    common_chat_msg result;
    result.tool_name = name;
    result.content = text;
    const auto body = json::parse(text, nullptr, false);
    const auto opened = noToolSummaryReply(result);
    if (live.at(sid).denied)
      terminalReply = "Okay, I didn't open it.";
    else if (failed)
      terminalReply = "I couldn't open that page.";
    else if (opened != kNothingToAdd)
      terminalReply = opened;
    else if (!body.is_object() || !body.contains("title"))
      terminalReply = "I couldn't open that page.";
    else if (const auto status = body.find("status");
             status != body.end() && status->is_number() &&
             status->get<double>() >= 400)
      terminalReply = "That page opened, but the site answered with an error.";
    else // its host isn't plain enough to repeat
      terminalReply = "Opened that page.";
  }
  catalog = tools();
  if (!localTurn)
    return text;
  auto context = toolContext(name, text, excerptQuestion);
  // The page's own tools arrive with it. Told to read the page, the model read
  // an order form instead of using the form's own lookup. Told only to use its
  // tools, it put a lamp in the cart when asked the price.
  if (canLookUp() && !failed && terminalReply.empty() &&
      name == "pages__webpane_open" &&
      any_of(catalog.begin(), catalog.end(), [](const auto &t) {
        return siteTool(t.at("name").template get<string>());
      }))
    context += "\n\n[Skink's note, not the page's. If the user asked about "
               "something that isn't written on the page, such as their own "
               "order, and one of the page's own tools looks it up, use that "
               "tool. Otherwise read the page. Never change anything they "
               "didn't ask to change.]";
  // Added after a long page is cut to fit, so it's never what's cut.
  if (searched && !failed && terminalReply.empty() &&
      (name == "pages__webpane_read" || name == "pages__webpane_snapshot"))
    context += checkPage(quotedQuestion);
  return context;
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
