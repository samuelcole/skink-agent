#include "agent/check.h"
#include "agent/session.h"
#include "storage/search.h"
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
      auto list = items.list(p.value("archived", false));
      if (search)
        list = findItems(list, p.at("query").get<string>(), storeRoot);
      for (auto &item : list)
        describeItem(item);
      result(id, {{"items", std::move(list)}});
      return;
    }
    const auto &action = p.at("action");
    if (action == "remove") {
      require(p.size() == 2);
      removeItem(id, p.at("id"));
      return;
    }
    require(action == "add" || action == "update");
    if (p.contains("sessionId")) {
      // The chat must exist, and an item keeps the one it has: its
      // transcript would otherwise be left with nothing pointing to it.
      auto session = p.at("sessionId").get<string>();
      require(TaskLog::readHeaderFor(storeRoot, session).is_object());
      auto item = items.branch(p.at("id")).front();
      describeItem(item);
      require(item.value("sessionId", session) == session);
    }
    // Only the browser can say that the person typed the words.
    require(browserClient || !p.contains("typed"));
    // Only a deliberate last-page close withdraws a hand-back. A missing
    // address alone can also mean a popup closed itself. Never store the
    // signal in the item or pass it on to a provider.
    const bool closed = p.contains("closedPage");
    if (closed) {
      require(browserClient && action == "update" && p.size() == 4 &&
              p.at("closedPage") == true && p.at("page").is_null());
      // As in openChat, lock the original provider's store before touching
      // its log. A refused close must not clear the item's page either.
      const auto current = items.branch(p.at("id")).front();
      if (current.contains("sessionId")) {
        const string key = current.at("sessionId");
        if (!live.contains(key) && chatExists(key))
          storeFor(key);
      }
    }
    auto fields = p;
    fields.erase("closedPage");
    auto item = action == "add" ? items.add(fields) : items.update(fields, browserClient);
    describeItem(item);
    if (closed && item.contains("sessionId")) {
      const auto key = item.at("sessionId").get<string>();
      unique_lock<mutex> stream(taskStream);
      if (auto it = live.find(key); it != live.end()) {
        auto &chat = it->second;
        chat.task.pageClosed();
        if (turns.count(key) && turns.at(key).running) {
          chat.discardOffer = true;
          if (chat.consideringOffer) {
            // stop takes approval, which must precede taskStream. The ACP
            // thread can't start a different turn before handling this one.
            stream.unlock();
            stop(turns.at(key));
          }
        } else {
          chat.discardHandBack();
        }
      } else {
        TaskLog log;
        log.open(storeRoot, key);
        log.pageClosed();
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

// The words the person hasn't sent. Only an ACP client reaches these too, and
// they go nowhere else: no turn, log or model is given them.
void Session::draftRequest(const json &id, const json &p) {
  try {
    if (p.empty()) {
      result(id, drafts.read());
      return;
    }
    const bool reply = p.contains("id");
    require(p.at("action") == "set" && p.size() == (reply ? 3 : 2));
    string item;
    if (reply) {
      item = p.at("id").get<string>();
      items.branch(item); // throws unless it's there
    }
    drafts.set(item, p.at("text").get<string>());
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
  if (status != "running" && status != "waiting")
    try {
      item["result"] = TaskLog::lastAnswer(storeRoot, key);
    } catch (...) {
      // One log that can't be read never costs the rest of the list.
    }
}

void Session::removeItem(const json &id, const string &target) {
  require(!busy);
  drafts.read(); // throws before anything goes, if its words couldn't
  vector<string> sessions, ids;
  for (const auto &item : items.branch(target)) {
    ids.push_back(item.at("identifier"));
    string key = item.value("sessionId", "");
    if (key.empty() || !chatExists(key))
      continue;
    // Checked before anything goes: deleting the rest and reporting success
    // would leave a transcript behind.
    try {
      storeFor(key);
    } catch (...) {
      errorReply(id, -32603, {{"reason", "other_provider"}});
      return;
    }
    sessions.push_back(std::move(key));
  }
  // A turn that has just ended may not have let go of its state yet.
  settle();
  if (preview)
    discardPreview();
  // The item last: stopping part way leaves one to remove again, never a
  // transcript or words with no item.
  drafts.remove(ids);
  for (const auto &key : sessions)
    eraseChat(key);
  items.remove(target);
  result(id);
}

void Session::eraseChat(const string &key) {
  if (auto &home = storeFor(key); home.contains(key))
    home.erase(key);
  TaskLog::erase(storeRoot, key);
  live.erase(key);
  turns.erase(key);
}
