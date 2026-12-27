#include "memory/site_privacy.h"
#include "agent/check.h"
#include "agent/session.h"
#include "platform/platform.h"
#include <system_error>
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;
void Session::send(json msg) {
  msg["jsonrpc"] = "2.0";
  if (clients)
    return clients->send(msg);
  lock_guard guard(output);
  cout << msg.dump() << endl;
}
void Session::result(json id, json body) {
  send({{"id", id}, {"result", body}});
}
void Session::errorReply(json id, int code, json data) {
  json error = {{"code", code}, {"message", "Unsupported or failed agent request"}};
  if (!data.is_null())
    error["data"] = std::move(data);
  send({{"id", id}, {"error", std::move(error)}});
}
json Session::memoryErrorData(const MemoryRefusal &refusal) {
  return {{"reason", "memory"},
          {"required", refusal.required},
          {"available", refusal.available}};
}
void Session::update(const string &key, string type, json data) {
  data["sessionUpdate"] = type;
  send({{"method", "session/update"},
        {"params", {{"sessionId", key}, {"update", data}}}});
}
// Left busy when no thread can be had, nothing would ever run again.
void Session::startWork(function<void()> work) {
  try {
    worker = thread(std::move(work));
  } catch (...) {
    busy = false;
    throw;
  }
}
bool Session::forAnyClient(const Turn &turn) {
  lock_guard guard(pendingPermissionGuard);
  return turn.pendingPermission &&
         Clients::ordinary(turn.pendingPermission->message);
}
bool Session::receive(Clients::Request &request) {
  if (clients)
    return clients->next(request);
  string line;
  if (!getline(cin, line))
    return false;
  request = {Clients::launcher, json::parse(line, nullptr, false)};
  return true;
}
void Session::handOver(json id, const json &params, const string &phone) {
  if (busy || !words.empty())
    return errorReply(std::move(id), -32603,
                      {{"reason", "not_sent"},
                       {"message", "Skink is still working on something else."}});
  Words said{std::move(id), params.at("sessionId"), ""};
  for (const auto &part : params.at("prompt"))
    said.text += part.at("text").get_ref<const string &>();
  require(!said.text.empty());
  const string request = "words-" + to_string(++wordsSerial);
  send({{"id", request},
        {"method", "_skink/words"},
        {"params",
         {{"sessionId", said.session}, {"phoneId", phone},
          {"prompt", json::array({{{"type", "text"}, {"text", said.text}}})}}}});
  words[request] = std::move(said);
}
void Session::serve(Provider *provider, const string &modelName) {
  localTools = provider && provider->id == "native";
  bool sampling = false;

  json config = json::object();
  json defaults =
      !provider ? json::object()
                : json{{"providerId", provider->id}, {"modelId", modelName}};
  Clients::Request request;
  while (receive(request)) {
    json id;
    const bool guest = request.client != Clients::launcher;
    try {
      auto &msg = request.message;
      id = msg["id"];
      if (!msg.contains("method")) {
        // The window won't send what another client typed. It says so here,
        // and yes by sending it.
        if (const auto said = guest || !id.is_string()
                                  ? words.end()
                                  : words.find(id.get<string>());
            said != words.end()) {
          const auto why = msg.value("/error/message"_json_pointer, json());
          json data = {{"reason", "not_sent"}};
          if (why.is_string())
            data["message"] = why;
          errorReply(said->second.asked, -32603, std::move(data));
          words.erase(said);
          continue;
        }
        lock_guard lock(approval);
        const auto asked = find_if(turns.begin(), turns.end(), [&](auto &t) {
          return !t.second.pending.empty() && id == t.second.pending;
        });
        // Only the window can say that it keeps memories off its pages.
        if (guest && (asked == turns.end() ||
                      !asked->second.pending.starts_with("approval-") ||
                      !clients->follows(request.client, asked->first) ||
                      !forAnyClient(asked->second)))
          continue;
        if (asked != turns.end() && !asked->second.decision) {
          Turn &turn = asked->second;
          auto outcome = msg["result"]["outcome"];
          turn.replied = msg["result"].value("/_meta/skink/replied"_json_pointer,
                                             json()) == true;
          turn.decision = !turn.replied && outcome.is_object() &&
                          outcome["outcome"] == "selected" &&
                          outcome["optionId"] == "allow";
          // Mark it resolved the instant the outcome is decided, not only
          // once approve() wakes up from its wait: a peek racing that
          // wakeup must never see "sent but not yet resolved" and re-send
          // an answer that already has one.
          {
            lock_guard<mutex> guard(pendingPermissionGuard);
            if (turn.pendingPermission)
              turn.pendingPermission->resolved = true;
          }
          changed.notify_all();
        }
        continue;
      }
      string m = msg.at("method");
      auto p = msg.value("params", json::object());
      if (guest && (m == "session/prompt" || m == "session/cancel" ||
                    m == "session/close"))
        require(clients->follows(request.client, p.at("sessionId")));
      if (m == "skink/preview" && id.is_null()) {
        if (localTools && !busy) {
          settle();
          sampling = false;
          discardPreview();
          anticipate(*provider, p);
        }
        continue;
      }
      const bool removing = m == "session/cancel" &&
                            p.contains("/_meta/skinkWords"_json_pointer);
      if (!guest && !removing && !busy && preview &&
          (m.starts_with("session/") || m == "_skink/prompt" ||
           m == "_skink/memory" ||
           m == "skink/discard" || m == "_goose/unstable/providers/complete")) {
        if (m == "skink/discard" && id.is_null()) {
          if (p.value("token", "") == preview->token)
            discardPreview();
          continue;
        }
        if (m != "session/prompt" ||
            p.value("sessionId", "") != preview->session ||
            !p.contains("_meta") || p.at("_meta").contains("skinkControl") ||
            p.at("_meta").value("skinkPreview", "") != preview->token)
          discardPreview();
      }
      if (m == "session/cancel") {
        const auto &named = p["sessionId"];
        const auto turn =
            named.is_string() ? turns.find(named.get<string>()) : turns.end();
        // Remove from the window may only cancel that phone's own work.
        // A delayed removal must not stop a newer turn in the same task.
        if (!guest && removing) {
          const auto &from = p.at("/_meta/skinkWords"_json_pointer);
          require(from.is_string() && !from.get_ref<const string &>().empty());
          const auto said = words.find(from.get<string>());
          if (said != words.end() && named == said->second.session) {
            errorReply(said->second.asked, -32603, {{"reason", "not_sent"}});
            words.erase(said);
          }
          if (turn != turns.end() && turn->second.running &&
              from == turn->second.guestWords)
            stop(turn->second);
        } else if (turn != turns.end() && turn->second.running)
          stop(turn->second);
        else if (!guest && busy && named == sid)
          stopped = true; // work that belongs to no turn
        if (!id.is_null())
          result(id);
        continue;
      }
      if (id.is_null())
        continue;
      if (!guest && sampling && (m == "session/new" || m == "session/load" ||
                       m == "session/prompt" || m == "_skink/prompt" ||
                       m == "session/close")) {
        if (busy)
          stop();
        if (worker.joinable())
          worker.join();
        sampling = false;
      }
      if (m == "initialize") {
        if (!guest) {
          if (const auto key = p.value("/_meta/skink/shareKey"_json_pointer, json());
              clients && key.is_string())
            clients->expect(key);
          offersOnOwn =
              p.value("/clientCapabilities/_meta/skink/onItsOwn"_json_pointer,
                      json()) == true;
        }
        json body = {{"protocolVersion", 1},
                     {"agentInfo", {{"name", "native"}, {"version", "0.2.0"}}},
                     {"agentCapabilities",
                      {{"loadSession", true},
                       {"sessionCapabilities",
                        {{"list", json::object()},
                         {"delete", json::object()},
                         {"close", json::object()}}},
                       {"mcpCapabilities", {{"http", true}}}}}};
        if (backgroundLoadActive) {
          // See modelStatusGuard: read-the-state and send-this-reply are
          // one step, ordered against the startup load's own completion.
          lock_guard<mutex> lock(modelStatusGuard);
          body["_meta"] = {{"skink", {{"model", modelStatus}}}};
          result(id, body);
        } else {
          result(id, body);
        }
      } else if (m == "_skink/memory") {
        // The session's own providers outlive every use of them.
        auto rest = memoryRequest(
            shared_ptr<Provider>(shared_ptr<void>(), provider), id, p);
        if (rest) {
          sampling = false;
          settle();
          stopped = false;
          busy = true;
          startWork(std::move(rest));
        }
      } else if (m == "skink/permissions" && !provider) {
        // Settings run in a dedicated --setup process. Neither model output
        // nor a page tool can submit a grant.
        result(id, p.empty() ? permissions.read() : permissions.replace(p));
      } else if (m == "skink/preferences") {
        // Preferences grant nothing, so (unlike skink/permissions) this
        // works in the main process too, not just --setup.
        result(id, p.empty() ? preferences.read() : preferences.replace(p));
      } else if (m == "skink/items") {
        require(provider);
        itemRequest(id, p);
      } else if (m == "skink/drafts") {
        require(provider);
        draftRequest(id, p);
      } else if (m == "skink/site-guides") {
        // From the window, never a page. It carries no words a person typed,
        // so an address that isn't plain is refused without saying why.
        const string action = p.at("action"), site = p.at("site");
        if (action == "forget") {
          require(p.size() == 2);
          siteGuides.forget(site);
          result(id);
        } else {
          require(action == "search" && p.size() == 4);
          // On trial, so only where SKINK_SITE_GUIDES is 1.
          const bool kept = siteGuidesOn() &&
                            siteGuides.keepSearch(site, p.at("path"), p.at("key"));
          result(id, {{"kept", kept}});
        }
      } else if (m == "skink/suggestions") {
        require(provider);
        suggestionRequest(id, p);
      } else if (m == "session/list") {
        lock_guard lock(approval);
        auto sessions = store.list(p, defaults);
        // A session whose first turn has started but not yet committed
        // (chats.json's own turns stay empty until it has) still belongs
        // here once its task log shows it started one. No committed
        // transcript means no search query can ever match it.
        // emptyEntries already filters to "started" sessions (a flag in
        // chats.json itself, set once at the first turn_start): no task
        // log needs to be opened here just to find that out.
        if (!(p.contains("_meta") && p.at("_meta").contains("query")))
          for (auto &entry : store.emptyEntries(p, defaults))
            sessions.push_back(std::move(entry));
        for (auto &entry : sessions) {
          string key = entry.at("sessionId");
          auto [status, identifier] = taskState(key);
          entry["_meta"]["status"] = status;
          entry["_meta"]["taskIdentifier"] = identifier;
        }
        result(id, {{"sessions", sessions}});
      } else if (m == "session/new" || m == "session/load") {
        optional<Clients::Only> only;
        if (clients)
          only.emplace(request.client);
        if (guest) {
          const string key = p.at("sessionId");
          // Don't rebind an open chat: the window owns its page server.
          if (live.contains(key)) {
            peekTask(key);
            result(id);
            continue;
          }
          require(!busy);
          settle();
          sampling = false;
          p["cwd"] = storeFor(key).info(key, defaults).at("cwd");
        }
        // Decided once, here, and passed in: openChat never re-derives
        // whether this is a peek from busy and sid itself. This
        // allows a read-only peek even while busy is true for reasons
        // other than a running turn (memory-control work on this same
        // session) - peekTask itself (via turnRunning) already reports
        // idleTaskStatus rather than "running" for that case.
        bool peek =
            m == "session/load" && busy && p.value("sessionId", "") == sid;
        require(provider);
        require(peek || !busy);
        if (!peek)
          settle();
        openChat(*provider, p, m == "session/load", peek, id, modelName);
      } else if (m == "session/delete") {
        require(provider && !busy);
        // A turn that has just ended may not have let go of its state yet.
        settle();
        auto key = p.at("sessionId").get<string>();
        store.erase(key);
        TaskLog::erase(storeRoot, key);
        live.erase(key);
        turns.erase(key);
        {
          lock_guard<mutex> guard(userWordsGuard);
          botChecks.erase(key);
          userWords.erase(key);
        }
        result(id);
      } else if (m == "session/close" && guest) {
        clients->unfollow(request.client, p.at("sessionId"));
        result(id);
      } else if (m == "session/close") {
        require(!busy);
        // A turn that has just ended may not have let go of its state yet.
        settle();
        const string key = p.at("sessionId");
        require(live.erase(key) == 1);
        turns.erase(key);
        result(id);
      } else if (m == "session/prompt" && guest) {
        handOver(id, p, clients->phone(request.client));
      } else if (m == "session/prompt" || m == "_skink/prompt") {
        const bool routed = m == "_skink/prompt";
        require(!busy && (!routed || browserClient));
        string key = p.at("sessionId");
        require(provider && live.contains(key));
        // This would send another provider's conversation to this one. A
        // routed prompt names its destination, which the client asked about.
        if (!routed && startedWith(key) != homeId &&
            p.value("_meta", json::object()).value("skinkShare", json()) !=
                true) {
          errorReply(id, -32603, {{"reason", "other_provider"}});
          continue;
        }
        string prompt, visible, recall;
        bool unsupported = false;
        for (auto &part : p.at("prompt")) {
          // Not even a well-formed content part (not an object, or its
          // "type" isn't a string). Reject visibly instead of throwing
          // into the top-level catch-all, and never start a turn for it.
          if (!part.is_object() || !part.contains("type") ||
              !part.at("type").is_string()) {
            unsupported = true;
            break;
          }
          const string type = part.at("type");
          if (type == "resource") {
            // A "resource" field, or any of its sub-fields, that doesn't
            // match the exact recall-URI shape doesn't just fail the
            // comparison below: the field can be the wrong JSON type
            // entirely (a number where "uri" or "mimeType" need a string,
            // "text" missing or non-string, "annotations" not an object).
            // None of that may throw; it must just not match, and the
            // resource is skipped like any other, never thrown on.
            auto resource = part.value("resource", json::object());
            auto annotations = part.value("annotations", json::object());
            auto uri = resource.is_object() ? resource.value("uri", json())
                                             : json();
            auto audience = annotations.is_object()
                                ? annotations.value("audience", json())
                                : json();
            if (resource.is_object() && !routed && provider->id == "native" &&
                uri.is_string() &&
                uri.get_ref<const string &>().starts_with(
                    "skink-memory://recall/") &&
                resource.value("mimeType", json()) == "text/plain" &&
                audience == json::array({"assistant"}) &&
                resource.contains("text") && resource.at("text").is_string()) {
              recall += resource.at("text").get<string>() + "\n\n";
              require(recall.size() <= 65536);
            }
            continue;
          }
          if (type != "text" || !part.contains("text") ||
              !part.at("text").is_string()) {
            // Neither a recognized resource nor well-formed text. Reject
            // visibly instead of throwing into the top-level catch-all,
            // and never start a turn for it.
            unsupported = true;
            break;
          }
          const auto &text = part.at("text").get_ref<const string &>();
          prompt += text;
          // Gecko sends assistant-only pointing nudges through session/prompt.
          auto annotations = part.value("annotations", json::object());
          if (!annotations.contains("audience") ||
              std::count(annotations.at("audience").begin(),
                         annotations.at("audience").end(), "user"))
            visible += text;
        }
        if (unsupported) {
          // live-only, by design - never logged to the task log and
          // never committed to chats.json. Nothing happened worth
          // recording: no turn ever started, and a reload has nothing
          // truthful to replay here (see README).
          sid = key;
          update(key, "agent_message_chunk",
                 {{"content",
                   {{"type", "text"},
                    {"text", "Skink can't read part of that message, so "
                             "nothing was done with it."}}}});
          result(id, {{"stopReason", "end_turn"}});
          continue;
        }
        require(!prompt.empty());
        // Another client's words, exactly as it sent them.
        const auto from = p.value("/_meta/skinkWords"_json_pointer, json());
        const auto said =
            from.is_string() ? words.find(from.get<string>()) : words.end();
        require(from.is_null() ||
                (said != words.end() && said->second.session == key &&
                 said->second.text == visible && visible == prompt));
        settle();
        const auto finishHandoff = [&](bool sent) {
          if (said == words.end())
            return;
          if (sent)
            result(said->second.asked, {{"_meta", {{"skink", {{"sent", true}}}}}});
          else
            errorReply(said->second.asked, -32603, {{"reason", "not_sent"}});
          words.erase(said);
        };
        // Gecko can request an automatic highlight after a denial, even
        // though the rejected search produced no passage to point at.
        auto &chat = live.at(key);
        // The window's button, pressed on a page with nothing typed. The page's
        // text is for the model alone, so nothing in it can pass for theirs.
        const bool looks =
            p.value("_meta", json::object()).value("skinkLook", false);
        require(!looks || visible.empty());
        if (visible.empty() && chat.denied && !looks) {
          result(id, {{"stopReason", "end_turn"}});
          continue;
        }
        chat.denied = false;
        sid = key;
        Turn &turn = turns[key];
        turn.sid = key;
        turn.chat = &chat;
        stopped = turn.stopped = false;
        turn.looks = looks;
        turn.onSelection =
            looks &&
            p.value("_meta", json::object()).value("skinkSelection", false);
        if (p.contains("_meta") && p.at("_meta").contains("skinkControl")) {
          require(!routed && localTools && !visible.empty() && visible == prompt &&
                  visible.size() <= 512);
          string controlId = p.at("_meta").at("skinkControlId");
          auto answer = ChatStore::receipt(p.at("_meta").at("skinkControl"));
          storeFor(key).importControls(
              key,
              json::array({{{"id", controlId},
                            {"words", visible},
                            {"action", p.at("_meta").at("skinkControl")}}}));
          {
            lock_guard<mutex> stream(taskStream);
            // A real thing that happened, recorded the same shape a run()
            // turn is, but with no live user_message_chunk: this shortcut
            // never echoes the question live, only its answer (below).
            // Logged only once per controlId, however many times this
            // exact shortcut is retried or repeated: hasReceipt asks the
            // log itself, not chats.json's own (separate) dedupe. A
            // repeat (already logged) sends no live answer chunk either,
            // the same nothing a later replay of the already-logged
            // receipt would send a second time: live stays equal to
            // replay for a retry, not just for the first try.
            bool already = chat.task.isOpen() && chat.task.hasReceipt(controlId);
            if (chat.task.isOpen() && !already) {
              chat.task.receiptTurn(controlId, visible, answer);
              storeFor(key).markStarted(key);
            }
            if (!already)
              update(key, "agent_message_chunk",
                     {{"content", {{"type", "text"}, {"text", answer}}}});
          }
          finishHandoff(true);
          result(id, {{"stopReason", "end_turn"}});
          continue;
        }

        // The browser says which messages the user typed. Others can carry
        // words that came from a page.
        const bool userTyped =
            !visible.empty() &&
            (!browserClient ||
             p.value("_meta", json::object()).value("skinkTyped", false));
        // Set by the window's own button, never by words: see handBackMeta.
        const bool handedBack =
            p.value("_meta", json::object()).value("skinkHandBack", false);
        turn.retry = browserClient && !looks && !handedBack &&
                     p.value("/_meta/skinkRetry"_json_pointer, json()) == true;
        // Persist only provenance, never the pairing ID or request ID. A
        // retry after reopening the chat still needs the same restrictions.
        if (said != words.end()) {
          turn.guestWords = from.get<string>();
          turn.fromGuest = true;
        } else if (!visible.empty() || looks || handedBack) {
          turn.guestWords.clear();
          // A missing start (for instance after a failed save) or another
          // message in between can't establish that this retry was local.
          const bool knownGuest = turn.retry && turn.fromGuest;
          turn.fromGuest = knownGuest || (turn.retry && clients);
          if (turn.retry && !knownGuest) {
            const auto events = chat.task.readEvents();
            for (auto it = events.rbegin(); it != events.rend(); ++it) {
              if (eventField<string>(*it, "type", "") != "turn_start" ||
                  eventField<string>(*it, "question", "") != visible)
                continue;
              // The launcher sends words, not a turn ID. If both people
              // sent these words we cannot safely infer a local retry.
              turn.fromGuest = eventField<bool>(*it, "fromGuest", false);
              if (turn.fromGuest)
                break;
            }
          }
        }
        turn.keepPage = turn.retry &&
                        p.value("/_meta/skinkHasPage"_json_pointer, json()) == true;
        // Only browser chrome writes this private method. Public prompts
        // ignore route fields, even in a Gecko process.
        // The session's own providers outlive every use of them.
        shared_ptr<Provider> target(shared_ptr<void>(), provider);
        if (routed) {
          const auto &route = p.at("route");
          if (route == "local") {
            require(!localTools);
            if (!alternateLocal) {
              const string model = storeRoot + "/../models/"
                  "NVIDIA-Nemotron-3.5-Bolt-E4B-UD-Q4_K_XL.gguf";
              // Loading the local model happens here, before run() ever
              // starts a turn. A failure here (no model file, or not enough
              // memory) must still leave a trace and a tagged reply, exactly
              // as a failure inside run() would, rather than escaping as a
              // bare, unrecorded error from the top-level catch below.
              try {
                auto candidate = localProvider(model, storeRoot, stopped);
                candidate->start();
                alternateLocal = std::move(candidate);
              } catch (const MemoryRefusal &refusal) {
                finishHandoff(false);
                lock_guard lock(approval);
                recordUnstarted(turn, visible, "memory", userTyped && !handedBack);
                errorReply(id, -32603, memoryErrorData(refusal));
                continue;
              } catch (...) {
                finishHandoff(false);
                lock_guard lock(approval);
                recordUnstarted(turn, visible, "failed", userTyped && !handedBack);
                errorReply(id, -32603, {{"reason", "turn_failed"}});
                continue;
              }
            }
            target = {shared_ptr<void>(), alternateLocal.get()};
          } else {
            target = configuredGateway(storeRoot, stopped, route);
          }
        }
        turn.localTurn = target->id == "native";
        const bool typed = userTyped && !turn.fromGuest && remembers(*target);
        turn.quickControl.clear();
        if (!routed && turn.localTurn && visible == prompt &&
            !visible.empty() && p.contains("_meta"))
          turn.quickControl = p.at("_meta").value("skinkQuick", "");
        takePlace(turn);
        busy = true;
        // Set here, synchronously, on this dispatch thread, not inside
        // run() itself on the worker thread: a session/list or a peek
        // decision reads it immediately after, with no window where busy
        // is already true for this turn but its running mark still isn't.
        turn.running = true;
        turn.plan = std::exchange(preview, nullopt);
        try {
          turn.worker = thread([this, &turn, target, id, prompt, visible, recall,
                           typed, userTyped, handedBack] {
            run(turn, target, id, prompt, visible, recall, typed, userTyped,
                handedBack);
          });
          finishHandoff(true);
        } catch (const system_error &) {
          finishHandoff(false);
          // No thread to be had. Left as it is, nothing would ever run again.
          turn.running = busy = false;
          turn.stopped = true;
          turn.plan.reset();
          lock_guard lock(approval);
          recordUnstarted(turn, visible, "failed", userTyped && !handedBack);
          errorReply(id, -32603, {{"reason", "turn_failed"}});
        }
      } else if (m.starts_with("_goose/unstable/")) {
        m.erase(0, string("_goose/unstable/").size());
        if (m == "providers/complete") {
          // Only the old UI asks this, and its memory stays with the local model.
          require(provider && provider->id == "native" && !busy);
          settle();
          sampling = false;
          vector<common_chat_msg> messages;
          auto add = [&](string role, string content) {
            common_chat_msg item;
            item.role = role;
            item.content = content;
            messages.push_back(std::move(item));
          };
          if (p.contains("system"))
            add("system", p.at("system"));
          require(p.at("messages").is_array() && !p.at("messages").empty());
          for (auto &part : p.at("messages")) {
            string role = part.at("role");
            require(role == "user" || role == "assistant");
            add(role, part.at("text"));
          }
          stopped = false;
          busy = true;
          startWork([this, provider, id, messages = std::move(messages)] {
            try {
              auto reply = provider->generate({"memory", messages, {}, {}});
              busy = false;
              result(id, {{"text", reply.content}});
            } catch (const MemoryRefusal &refusal) {
              busy = false;
              errorReply(id, -32603, memoryErrorData(refusal));
            } catch (const ModelMissing &) {
              busy = false;
              errorReply(id, -32603, {{"reason", "model_missing"}});
            } catch (...) {
              busy = false;
              errorReply(id, -32603);
            }
          });
          sampling = true;
        } else if (m == "defaults/read")
          result(id, defaults);
        else if (m == "config/read")
          result(id, {{"value", config[p.at("key").get<string>()]}});
        else if (m == "config/upsert") {
          config[p.at("key").get<string>()] = p.at("value");
          result(id);
        } else if (m == "config/read-all")
          result(id, {{"config", config}});
        else if (m == "providers/list" && !provider)
          result(id, {{"entries", json::array()}});
        else if (m == "providers/list")
          result(id,
                 {{"entries", json::array({{{"providerId", provider->id},
                                            {"providerName", provider->name},
                                            {"description", provider->name},
                                            {"featured", false},
                                            {"visibleInSetup", false},
                                            {"deprecated", false},
                                            {"setupSteps", json::array()},
                                            {"supportsRefresh", false},
                                            {"refreshing", false},
                                            {"models", json::array()},
                                            {"stale", false},
                                            {"defaultModel", modelName},
                                            {"configured", true},
                                            {"available", true},
                                            {"providerType", "Custom"},
                                            {"configKeys", json::array()}}})}});
        else if (m == "session/live-voice/availability")
          result(id, {{"status", "unavailable"}, {"message", "No voice"}});
        else if (m == "config/extensions/list" ||
                 m == "session/extensions/list")
          result(id, {{"extensions", json::array()}});
        else if (browserClient && (m == "tools/list" || m == "tools/call" ||
                                   m == "resources/read"))
          frame(id, m, p);
        else if (m == "tools/list")
          result(id, {{"tools", json::array()}});
        else if (m == "session/rename") {
          require(provider);
          lock_guard lock(approval);
          store.rename(p.at("sessionId"), p.at("title"));
          result(id);
        } else if (m == "session/info") {
          lock_guard lock(approval);
          result(id, {{"session", store.info(p.at("sessionId"), defaults)}});
        } else if (m == "session/extensions/add") {
          require(!busy);
          auto &bound = live.at(p.at("sessionId")).endpoint;
          auto incoming = endpoint(p.at("extension").at("server"));
          require(bound.first.empty() || incoming == bound);
          bound = std::move(incoming);
          result(id);
        } else if (m == "providers/canonical-model-info" ||
                   m == "session/system-prompt/set" ||
                   m == "config/extensions/add")
          result(id);
        else
          errorReply(id, -32601);
      } else
        errorReply(id, -32601);
    } catch (const MemoryRefusal &refusal) {
      if (!id.is_null())
        errorReply(id, -32603, memoryErrorData(refusal));
    } catch (const PersonalRecord &) {
      if (!id.is_null())
        errorReply(id, -32603, {{"reason", "personal_details"}});
    } catch (...) {
      if (!id.is_null())
        errorReply(id, -32602);
    }
  }
  stop();
  stopFrames();
  settle();
  discardPreview();
  closeMemory();
}

void Session::start(const string &source, const string &root, bool gecko) {
  browserClient = gecko;
  storeRoot = root;
  permissions.open(root);
  preferences.open(root);
  siteGuides.open(root);
  items.open(root);
  drafts.open(root);
  suggestions.open(root);
  const char *gate = std::getenv("SKINK_BROWSER_APPROVALS");
  browserApprovals = gecko && gate && string(gate) == "1";
  onlineMemory = gecko && environmentVariable("SKINK_ONLINE_MEMORY") == "1";
  auto provider = selectProvider(source, root, stopped);
  const auto share = gecko && provider ? environmentVariable("SKINK_SHARE_SOCKET") : "";
  // Opt-in, gecko mode with the local provider only; everything else
  // loads exactly as before.
  backgroundLoadActive = gecko && provider && provider->id == "native" &&
                        environmentVariable("SKINK_BACKGROUND_LOAD") == "1";
  string model;
  if (provider) {
    homeId = provider->id;
    store.open(provider->store.c_str());
    openMemory(*provider);
    if (backgroundLoadActive) {
      // Local::start() always returns this fixed ID regardless of outcome.
      model = "local";
      modelStatus = {{"state", "loading"}};
    } else {
      model = provider->start();
      require(!model.empty());
    }
  }
  if (!share.empty())
    clients = make_unique<Clients>(share);
  if (gecko)
    cout << "skink-agent 0.2.0" << endl;
  // Strictly after the ready line: nothing the background load's own
  // completion sends may ever precede it on stdout.
  if (backgroundLoadActive)
    provider->startBackground(
        [this](ModelLoadOutcome outcome) { onModelLoadDone(outcome); });
  serve(provider.get(), model);
}

// Runs off the background loader's own thread (see Provider::startBackground),
// never the main stdin-reading thread. See modelStatusGuard for why this
// must read-or-write modelStatus and send its message as one step.
void Session::onModelLoadDone(const ModelLoadOutcome &outcome) {
  json status;
  if (outcome.ok)
    status = {{"state", "ready"}};
  else if (outcome.memory)
    status = {{"state", "failed"},
              {"reason", "memory"},
              {"required", outcome.required},
              {"available", outcome.available}};
  else if (outcome.missing)
    status = {{"state", "failed"}, {"reason", "model_missing"}};
  else
    status = {{"state", "failed"}, {"reason", "load_failed"}};
  lock_guard<mutex> lock(modelStatusGuard);
  modelStatus = status;
  send({{"method", "_skink/model"}, {"params", modelStatus}});
}
