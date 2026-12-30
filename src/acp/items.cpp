#include "agent/check.h"
#include "agent/session.h"
#include "storage/search.h"
#include "tools/archive.h"
#include "tools/lookup.h"
using namespace std;
using json = nlohmann::json;

// Only an ACP client reaches this. No page tool and no model output can add
// to the list or change it.
void Session::itemRequest(const json &id, const json &p) {
  try {
    if (!p.contains("action")) {
      const bool search = p.contains("query");
      require(p.empty() ||
              (p.size() == (search ? 2 : 1) && p.at("archived").is_boolean()));
      require(!search || (p.at("archived") == true && p.at("query").is_string()));
      json list;
      items.locked([&] {
        list = items.list(p.value("archived", false));
        if (search)
          list = findItems(list, p.at("query").get<string>(), storeRoot);
        for (auto &item : list)
          describeItem(item);
      });
      result(id, {{"items", std::move(list)}});
      return;
    }
    const auto &action = p.at("action");
    if (action == "remove") {
      require(p.size() == 2);
      require(!occupied(""));
      if (preview)
        discardPreview();
      // A turn is joined before the list it may still read is locked. One can
      // end while this waits for the lock, so then it's let go of again.
      for (bool ended = true; ended;) {
        settle();
        items.locked([&] {
          ended = endedIn(items.branch(p.at("id")));
          if (!ended)
            removeItem(id, p.at("id"));
        });
      }
      return;
    }
    require(action == "add" || action == "update");
    // Only the browser can say that the person typed the words.
    require(browserClient || !p.contains("typed"));
    json item;
    // Until the chat is known, an error says that the list can't be read: the
    // browser then knows that nothing was withdrawn yet.
    bool closing = p.contains("closedPage");
    if (closing)
      require(browserClient && action == "update" && p.size() == 4 &&
              p.at("closedPage") == true && p.at("page").is_null());
    if (action == "add") {
      item = items.add(p);
    } else {
      const auto update = [&] {
        // Validate and describe the link under the same lock as the edit.
        if (p.contains("sessionId")) {
          auto session = p.at("sessionId").get<string>();
          require(TaskLog::readHeaderFor(storeRoot, session).is_object());
          auto previous = items.branch(p.at("id")).front().value("sessionId", "");
          require(previous.empty() || previous == session || !chatExists(previous));
        }
        auto fields = p;
        // Only a deliberate last-page close withdraws a hand-back. A missing
        // address alone can also mean a popup closed itself. Never store the
        // signal in the item or pass it on to a provider.
        if (fields.erase("closedPage")) {
          const auto session = items.branch(p.at("id")).front().value("sessionId", "");
          closing = false;
          pageClosed(session);
        }
        item = items.updateLocked(fields, browserClient);
        describeItem(item);
      };
      try {
        items.locked(update);
      } catch (const exception &e) {
        if (closing)
          throw ItemsUnreadable(e.what());
        throw;
      }
    }
    result(id, {{"item", std::move(item)}});
  } catch (const ItemsUnreadable &) {
    errorReply(id, -32603, {{"reason", "items_unreadable"}});
  } catch (const DraftsUnreadable &) {
    errorReply(id, -32603, {{"reason", "drafts_unreadable"}});
  } catch (const NoSpace &) {
    errorReply(id, -32603, {{"reason", "no_space"}});
  }
}

// With the list locked, so the item can't get another chat meanwhile. What was
// left on the page is withdrawn, now and after a restart. It's written down
// before the address goes. If it can't be, the address stays and the client
// can try again, but what was left is withdrawn all the same: they closed it.
void Session::pageClosed(const string &key) {
  if (key.empty())
    return;
  const auto open = live.find(key);
  const auto turn = turns.find(key);
  exception_ptr failed;
  bool resuming = false;
  TaskLog log;
  if (open == live.end())
    try {
      if (!filesystem::exists(TaskLog::logPath(storeRoot, key)))
        return;
      {
        // As in openChat: another process may have this chat.
        lock_guard lock(approval);
        storeFor(key);
      }
      log.open(storeRoot, key);
    } catch (...) {
      failed = current_exception();
    }
  {
    // All at once, so that no offer from before it is written after it.
    lock_guard<mutex> stream(taskStream);
    if (!failed)
      try {
        (open == live.end() ? log : open->second.task).pageClosed();
        unsavedCloses.erase(key);
      } catch (...) {
        failed = current_exception();
      }
    if (failed)
      unsavedCloses.insert(key);
    if (open != live.end()) {
      ++open->second.closes;
      resuming = turn != turns.end() && turn->second.running && turn->second.resuming;
    }
  }
  if (resuming)
    endResumed(turn->second);
  if (failed)
    rethrow_exception(failed);
}

// Ends work taken up from a page that's closed now.
void Session::endResumed(Turn &turn) {
  {
    // A question about something else isn't withdrawn with the page. One that
    // was never sent is nobody's to answer.
    lock_guard<mutex> guard(pendingPermissionGuard);
    const auto &asked = turn.pendingPermission;
    if (asked && asked->sent && !asked->resolved &&
        (asked->title == kSearchTool || archiveTool(asked->title))) {
      turn.endsWithCall = true;
      return;
    }
  }
  stop(turn); // takes approval, which comes before taskStream
}

// The words the person hasn't sent. Only an ACP client reaches these too, and
// they go nowhere else: no turn, log or model is given them.
void Session::draftRequest(const json &id, const json &p) {
  try {
    if (p.empty()) {
      json words;
      items.locked([&] { words = drafts.read(); });
      result(id, words);
      return;
    }
    const bool reply = p.contains("id");
    require(p.at("action") == "set" && p.size() == (reply ? 3 : 2));
    items.locked([&] {
      string item;
      if (reply) {
        item = p.at("id").get<string>();
        items.branch(item); // throws unless it's still there
      }
      drafts.setLocked(item, p.at("text").get<string>());
    });
    result(id);
  } catch (const NoSpace &) {
    errorReply(id, -32603, {{"reason", "no_space"}});
  } catch (const ItemsUnreadable &) {
    errorReply(id, -32603, {{"reason", "items_unreadable"}});
  } catch (const DraftsUnreadable &) {
    errorReply(id, -32603, {{"reason", "drafts_unreadable"}});
  }
}

// Gone only when nothing of it is left. A chat whose log can't be read
// still exists: forgetting it would leave a transcript nothing points to.
bool Session::chatExists(const string &key) const {
  error_code error;
  auto log = filesystem::status(TaskLog::logPath(storeRoot, key), error);
  return log.type() != filesystem::file_type::not_found || store.contains(key);
}

// What the item's chat shows now, read from its task log and never stored
// in the list. A chat that was deleted on its own leaves no trace here.
void Session::describeItem(json &item) {
  if (!item.contains("sessionId"))
    return;
  string key = item.at("sessionId");
  if (!chatExists(key)) {
    item.erase("sessionId");
    return;
  }
  auto [status, identifier] = taskState(key);
  item["status"] = status;
  if (!identifier.empty())
    item["taskIdentifier"] = identifier;
  if (status != "running" && status != "waiting" && status != "queued")
    try {
      auto [answer, signIn] = TaskLog::lastResult(storeRoot, key);
      item["result"] = std::move(answer);
      if (status == "failed" && !signIn.is_null())
        item["stopReason"] = std::move(signIn);
    } catch (...) {
      // One log that can't be read never costs the rest of the list.
    }
}

// Whether a turn of these has ended and isn't joined yet. Throws if one is
// still at work.
bool Session::endedIn(const json &branch) const {
  bool ended = false;
  for (const auto &item : branch) {
    const auto turn = turns.find(item.value("sessionId", ""));
    if (turn == turns.end() || !turn->second.worker.joinable())
      continue;
    require(!turn->second.active);
    ended = true;
  }
  return ended;
}

void Session::removeItem(const json &id, const string &target) {
  drafts.read(); // throws before anything goes, if its words couldn't
  Removal removal{drafts, storeRoot, items.branch(target), {}};
  for (const auto &item : removal.branch) {
    string key = item.value("sessionId", "");
    if (key.empty() || !chatExists(key))
      continue;
    require(!occupied(key));
    // Checked before anything goes: deleting the rest and reporting success
    // would leave a transcript behind.
    try {
      removal.chats.emplace(key, &storeFor(key));
    } catch (const NoSpace &) {
      throw;
    } catch (...) {
      errorReply(id, -32603, {{"reason", "other_provider"}});
      return;
    }
  }
  removalPending = true;
  items.removeLocked(target, &removal);
  removalPending = false;
  for (const auto &[key, home] : removal.chats) {
    live.erase(key);
    turns.erase(key);
  }
  result(id);
}
