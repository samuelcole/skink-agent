#include "agent/check.h"
#include "agent/session.h"
using namespace std;
using json = nlohmann::json;

// Only an ACP client reaches this. No page tool and no model output can add
// to the list or change it.
void Session::itemRequest(const Provider &provider, const json &id,
                          const json &p) {
  try {
    if (!p.contains("action")) {
      require(p.empty() || (p.size() == 1 && p.at("archived").is_boolean()));
      auto list = items.list(p.value("archived", false));
      for (auto &item : list)
        describeItem(item);
      result(id, {{"items", std::move(list)}});
      return;
    }
    const auto &action = p.at("action");
    if (action == "remove") {
      require(p.size() == 2);
      removeItem(provider, id, p.at("id"));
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
    auto item = action == "add" ? items.add(p) : items.update(p);
    describeItem(item);
    result(id, {{"item", std::move(item)}});
  } catch (const ItemsUnreadable &) {
    errorReply(id, -32603, {{"reason", "items_unreadable"}});
  }
}

// What the item's chat shows now, read from its task log and never stored
// in the list. A chat that was deleted on its own leaves no trace here.
void Session::describeItem(json &item) {
  if (!item.contains("sessionId"))
    return;
  string key = item.at("sessionId");
  try {
    auto header = TaskLog::readHeaderFor(storeRoot, key);
    require(header.is_object());
    auto [status, identifier] = taskState(key);
    item["status"] = status;
    item["taskIdentifier"] = identifier;
    if (status != "running" && status != "waiting")
      item["result"] = TaskLog::lastAnswer(storeRoot, key);
  } catch (...) {
    item.erase("sessionId");
  }
}

void Session::removeItem(const Provider &provider, const json &id,
                         const string &target) {
  require(!busy);
  vector<string> sessions;
  for (auto &item : items.branch(target)) {
    describeItem(item);
    if (!item.contains("sessionId"))
      continue;
    string key = item.at("sessionId");
    // Each provider keeps its own chats, and this process can only delete
    // from its own. Deleting the rest and reporting success would leave a
    // transcript behind.
    if (key.substr(0, key.rfind('-')) != provider.id) {
      errorReply(id, -32603, {{"reason", "other_provider"}});
      return;
    }
    sessions.push_back(std::move(key));
  }
  if (preview)
    discardPreview();
  // Chats first: stopping part way leaves an item to remove again, never a
  // transcript with no item.
  for (const auto &key : sessions)
    eraseChat(key);
  items.remove(target);
  result(id);
}

void Session::eraseChat(const string &key) {
  if (store.contains(key))
    store.erase(key);
  TaskLog::erase(storeRoot, key);
  live.erase(key);
}
