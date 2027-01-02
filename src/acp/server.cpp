#include "memory/site_privacy.h"
#include "agent/check.h"
#include "agent/session.h"
#include "platform/platform.h"
#include "providers/provider.h"
#include <hash/hash.h>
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
// Only the dispatch thread creates the provider. Either a turn or a
// memory check can be first to load it, after taking its place in line.
shared_ptr<Provider> Session::routedLocal() {
  if (!alternateLocal)
    alternateLocal = localProvider(
        storeRoot + "/../models/NVIDIA-Nemotron-3.5-Bolt-E4B-UD-Q4_K_XL.gguf",
        storeRoot, stopped);
  return alternateLocal;
}

void Session::loadAlternate(Provider &provider) {
  call_once(localStarted, [&] { provider.start(); });
}

void Session::serve(Provider *provider, const string &modelName) {
  localTools = provider && provider->id == "native";
  if (provider)
    joinAccount(*provider);
  bool sampling = false;

  json config = json::object();
  json defaults =
      !provider ? json::object()
                : json{{"providerId", provider->id}, {"modelId", modelName}};
  string line;
  while (getline(cin, line)) {
    json id;
    try {
      auto msg = json::parse(line);
      id = msg["id"];
      if (!msg.contains("method")) {
        lock_guard lock(approval);
        const auto asked = find_if(turns.begin(), turns.end(), [&](auto &t) {
          return !t.second.pending.empty() && id == t.second.pending;
        });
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
      // Even rollback may have been refused. Don't let a later chat save
      // be overwritten when the original file can finally be restored.
      // Stop saves nothing by itself, so it never waits for that.
      if (removalPending && msg.value("method", "") != "session/cancel") {
        try {
          if (items.removalPending())
            items.locked([] {});
          removalPending = false;
        } catch (const NoSpace &) {
          if (!id.is_null())
            errorReply(id, -32603, {{"reason", "no_space"}});
          continue;
        } catch (const exception &) { // another process has the list
          if (!id.is_null())
            errorReply(id, -32603, {{"reason", "items_unreadable"}});
          continue;
        }
      }
      string m = msg.at("method");
      auto p = msg.value("params", json::object());
      if (m == "skink/preview" && id.is_null()) {
        if (localTools && !occupied()) {
          settle();
          sampling = false;
          discardPreview();
          anticipate(*provider, p);
        }
        continue;
      }
      if (preview && !occupied() &&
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
        if (turn != turns.end() && turn->second.running)
          stop(turn->second);
        else if (busy && named == sid)
          stopped = true; // work that belongs to no turn
        stopLearning(); // any Stop ends optional work, not other people's turns
        if (!id.is_null())
          result(id);
        continue;
      }
      if (id.is_null())
        continue;
      if (sampling && (m == "session/new" || m == "session/load" ||
                       m == "session/prompt" || m == "_skink/prompt" ||
                       m == "session/close")) {
        if (busy)
          stop();
        // Removing an item may already have joined the completed sample.
        if (worker.joinable())
          worker.join();
        sampling = false;
      }
      if (m == "initialize") {
        const auto asks = p.value("_meta", json::object());
        const auto skink = asks.is_object() ? asks.value("skink", json()) : json();
        // It can't change while a task runs by the other rule.
        if (!occupied())
          severalTasks =
              skink.is_object() && skink.value("severalTasks", json()) == true;
        offersOnOwn =
            p.value("/clientCapabilities/_meta/skink/onItsOwn"_json_pointer,
                    json()) == true;
        json body = {{"protocolVersion", 1},
                     {"agentInfo", {{"name", "native"}, {"version", "0.2.0"}}},
                     {"agentCapabilities",
                      {{"loadSession", true},
                       {"sessionCapabilities",
                        {{"list", json::object()},
                         {"delete", json::object()},
                         {"close", json::object()}}},
                       {"mcpCapabilities", {{"http", true}}}}}};
        if (severalTasks)
          body["_meta"]["skink"]["severalTasks"] = true;
        if (severalTasks && browserClient)
          body["_meta"]["skink"]["stopReason"] = true;
        if (backgroundLoadActive) {
          // See modelStatusGuard: read-the-state and send-this-reply are
          // one step, ordered against the startup load's own completion.
          lock_guard<mutex> lock(modelStatusGuard);
          body["_meta"]["skink"]["model"] = modelStatus;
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
          settleAll();
          stopped = false;
          busy = true;
          startWork(std::move(rest));
        }
      } else if (m == "_skink/chat_provenance") {
        require(provider && browserClient && !browserApprovals && p.size() == (p.contains("target") ? 3 : 2));
        const string key = p.at("sessionId"), account = p.at("account");
        require(!account.empty() && account.size() <= 256);
        json classified = {{"priorUse", chatProvenance(key, account)}};
        if (p.contains("target")) {
          const auto crossing = retentionCrossing(key, p.at("target"));
          classified["retentionCrossing"] = crossing;
          if (crossing == "fromZero" && priorOtariNoTraining(key))
            classified["priorOtariNoTraining"] = true;
        }
        result(id, std::move(classified));
      } else if (m == "_skink/leave") {
        // From the window, never a page. It carries no key and grants nothing.
        require(browserClient && p.size() == (p.contains("reason") ? 3 : 2));
        const string api = p.at("api"), account = p.at("account");
        require(!account.empty());
        // Without an address it's only about what was typed before Skink was
        // last closed. The window may not have used the account since.
        if (api.empty())
          forgetLeftOver("/" + account);
        else
          leaveAccount("gateway-" + hash_sha256_hex(api.data(), api.size()) +
                       "/" + account, p.value("reason", "signed_out"));
        result(id);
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
      } else if (m == "skink/site-episode") {
        require(provider && browserClient && !browserApprovals && siteLearningOn() &&
                environmentVariable("SKINK_SITE_EPISODES") == "1" && memoryEnabled && !memoryStopped);
        // Concurrent tasks can record visits, not teach workflows from hand input.
        if (severalTasks)
          require(environmentVariable("SKINK_BROWSING_MEMORY") == "1" &&
                  (p.at("action") == "start" || p.at("action") == "observe"));
        if (p.at("action") == "observe")
          observeVisit(*provider, id, p);
        else
          result(id, siteEpisode(p));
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
        // Decided once, here, and passed in: openChat never re-derives
        // whether this is a peek from what is running. This
        // allows a read-only peek even while busy is true for reasons
        // other than a running turn (memory-control work on this same
        // session) - peekTask itself (via turnRunning) already reports
        // idleTaskStatus rather than "running" for that case.
        const string named =
            m == "session/load" ? p.at("sessionId").get<string>() : "";
        const auto turn = turns.find(named);
        const bool peek = m == "session/load" &&
                          ((busy && named == sid) ||
                           (turn != turns.end() && turn->second.active));
        require(provider);
        require(peek || !occupied(named));
        if (!peek)
          settle();
        openChat(*provider, p, m == "session/load", peek, id, modelName);
      } else if (m == "session/delete") {
        auto key = p.at("sessionId").get<string>();
        require(provider && !occupied(key));
        // A turn that has just ended may not have let go of its state yet.
        settle();
        store.erase(key);
        dropLeftOver(key);
        TaskLog::erase(storeRoot, key);
        live.erase(key);
        turns.erase(key);
        {
          lock_guard<mutex> guard(userWordsGuard);
          botChecks.erase(key);
          userWords.erase(key);
        }
        result(id);
      } else if (m == "session/close") {
        const string key = p.at("sessionId");
        require(!occupied(key));
        // A turn that has just ended may not have let go of its state yet.
        settle();
        require(live.erase(key) == 1);
        turns.erase(key);
        result(id);
      } else if (m == "session/prompt" || m == "_skink/prompt") {
        const bool routed = m == "_skink/prompt";
        string key = p.at("sessionId");
        require(!occupied(key) && (!routed || browserClient));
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
        settle();
        // Gecko can request an automatic highlight after a denial, even
        // though the rejected search produced no passage to point at.
        auto &chat = live.at(key);
        // The window's button, pressed on a page with nothing typed. The page's
        // text is for the model alone, so nothing in it can pass for theirs.
        const bool looks =
            p.value("_meta", json::object()).value("skinkLook", false);
        require(!looks || visible.empty());
        // Set by the window's own button, never by words: see handBackMeta.
        const bool handedBack =
            p.value("_meta", json::object()).value("skinkHandBack", false);
        // It may have been pressed just before the page was closed.
        const bool withdrawn = handedBack && chat.closes &&
                               !(chat.leftOffered && chat.stands(chat.leftUndone));
        if (withdrawn || (visible.empty() && chat.denied && !looks)) {
          result(id, {{"stopReason", "end_turn"}});
          continue;
        }
        chat.denied = false;
        sid = key;
        Turn &turn = turns[key];
        turn.sid = key;
        turn.chat = &chat;
        stopped = turn.stopped = turn.endsWithCall = false;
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
          result(id, {{"stopReason", "end_turn"}});
          continue;
        }

        // The browser says which messages the user typed. Others can carry
        // words that came from a page.
        const bool userTyped =
            !visible.empty() &&
            (!browserClient ||
             p.value("_meta", json::object()).value("skinkTyped", false));
        turn.retry = browserClient && !looks && !handedBack &&
                     p.value("/_meta/skinkRetry"_json_pointer, json()) == true;
        turn.keepPage = turn.retry &&
                        p.value("/_meta/skinkHasPage"_json_pointer, json()) == true;
        // Said for this message alone, and only by the window. Trying again,
        // handing back the page or asking about it is a press, not speech.
        turn.spoken = browserClient && !browserApprovals && userTyped && !looks &&
                      !handedBack && !turn.retry &&
                      p.value("/_meta/skinkSpoken"_json_pointer, json()) == true;
        // Only browser chrome writes this private method. Public prompts
        // ignore route fields, even in a Gecko process.
        // The session's own providers outlive every use of them.
        shared_ptr<Provider> target(shared_ptr<void>(), provider);
        if (routed) {
          const auto &route = p.at("route");
          if (route == "local") {
            require(!localTools);
            target = routedLocal();
          } else {
            target = configuredGateway(storeRoot, stopped, route);
            joinAccount(*target);
          }
        }
        turn.who = target->who();
        turn.left.reset();
        turn.localTurn = target->id == "native";
        const string model = routed ? (turn.localTurn ? "" : p.at("route").at("model").get<string>()) : modelName;
        turn.aiSnapshot = nullptr;
        if (browserClient && !browserApprovals && !turn.localTurn) {
          auto ai = readAISnapshot(p.value("/_meta/skinkAI"_json_pointer, json()));
          if (ai.is_object() && ai.at("model") == model)
            turn.aiSnapshot = std::move(ai);
        }
        if (!turn.localTurn) {
          lock_guard guard(memoryGuard);
          newestJudges[target->who()] = {target, turn.aiSnapshot};
        }
        if (remembers(*target))
          takeUp(target, turn.aiSnapshot);
        turn.alternate = alternateLocal && target.get() == alternateLocal.get();
        turn.line = severalTasks ? &lineFor(*target) : nullptr;
        const bool reply =
            p.value("_meta", json::object()).value("skinkReply", false);
        catalogSession = key;
        const bool typed = userTyped && remembers(*target);
        // The browser says this on every message. A missing or odd value
        // never lets a private window use or teach a guide.
        turn.siteTrace.reset();
        turn.useSteps = siteLearningOn() && browserClient && !browserApprovals &&
                        memoryEnabled &&
                        p.value("/_meta/privateBrowsing"_json_pointer, json()) == false;
        turn.writingContext.clear();
        if (!turn.useSteps || (!chat.writingAccount && !chat.history.empty()) ||
            (chat.writingAccount && (chat.writingAccount != target->left || chat.writingModel != model)))
          chat.mayContinue = false;
        chat.writingModel = model;
        chat.writingAccount = target->left;
        if (turn.useSteps && userTyped && !handedBack && !turn.retry && !looks)
          try {
            turn.siteTrace.emplace().generation = siteGuides.generation();
          } catch (...) {
            turn.siteTrace.reset(); // unreadable notes mustn't stop a prompt
          }
        turn.quickControl.clear();
        if (!routed && turn.localTurn && visible == prompt &&
            !visible.empty() && p.contains("_meta"))
          turn.quickControl = p.at("_meta").value("skinkQuick", "");
        // Workers can reach the queue out of order, especially when one
        // has a long message to log. Reserve their places in receipt order.
        turn.place = turn.line ? turn.line->join(reply) : 0;
        // A peek can precede the worker's first update. Don't announce a
        // waiting prompt as running: the window may need to withdraw it.
        turn.queued = turn.line && !turn.line->has(turn.place);
        // Only a turn that starts alone and isn't interrupted can ask for a note.
        turn.learnStopped = occupied();
        turn.active = true;
        takePlace(turn);
        // Set here, synchronously, on this dispatch thread, not inside
        // run() itself on the worker thread: a session/list or a peek
        // decision reads it immediately after, with no window where the turn
        // is already active but its running mark still isn't.
        turn.closes = chat.closes;
        turn.resuming = handedBack; // typed words may mean it too: see run()
        turn.running = true;
        turn.plan = std::exchange(preview, nullopt);
        try {
          turn.worker = thread([this, &turn, target, id, prompt, visible, recall,
                           typed, userTyped, handedBack] {
            run(turn, target, id, prompt, visible, recall, typed, userTyped,
                handedBack);
          });
        } catch (const system_error &) {
          diagnoseTurn(storeRoot, TurnError::system, TurnStage::worker);
          // No thread to be had. Left as it is, nothing would ever run again.
          leaveLine(turn);
          turn.queued = false;
          turn.running = turn.active = false;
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
          require(provider && provider->id == "native" && !occupied());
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
          require(!occupied(p.at("sessionId").get<string>()));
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
  for (auto &[key, turn] : turns)
    if (!turn.stopped)
      turn.closing = true;
  stop();
  stopFrames();
  settleAll();
  discardPreview();
  closeMemory();
}

void Session::start(const string &source, const string &root, bool gecko) {
  browserClient = gecko;
  storeRoot = root;
  permissions.open(root);
  preferences.open(root);
  siteGuides.open(root, [this] { return memoryEnabled && !memoryStopped; }, siteLearningOn());
  try {
    items.open(root);
  } catch (const Items::Held &) {
    throw StoreInUse();
  }
  drafts.open(root);
  suggestions.open(root);
  const char *gate = std::getenv("SKINK_BROWSER_APPROVALS");
  browserApprovals = gecko && gate && string(gate) == "1";
  onlineMemory = gecko && environmentVariable("SKINK_ONLINE_MEMORY") == "1";
  auto provider = selectProvider(source, root, stopped);
  // Opt-in, gecko mode with the local provider only; everything else
  // loads exactly as before.
  backgroundLoadActive = gecko && provider && provider->id == "native" &&
                        environmentVariable("SKINK_BACKGROUND_LOAD") == "1";
  string model;
  if (provider) {
    homeId = provider->id;
    try {
      store.open(provider->store.c_str(), items, Items::kLongestWait);
    } catch (const Items::Held &) {
      throw StoreInUse();
    }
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
