#include "agent/session.h"
#include "agent/check.h"
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;

string Session::taskStatusForStopReason(const string &stopReason) {
  if (stopReason == "cancelled")
    return "cancelled";
  if (stopReason == "failed" || stopReason == "memory")
    return "failed";
  return "idle"; // end_turn, max_tokens: the agent is free again either way.
}

void Session::sendTask(const string &key, const string &status,
                       const optional<string> &stopReason,
                       const json &waiting) {
  if (!live.contains(key) || !live.at(key).task.isOpen())
    return;
  json task = {{"identifier", live.at(key).task.identifier}, {"status", status}};
  if (stopReason)
    task["stopReason"] = *stopReason;
  if (!waiting.is_null())
    task["waiting"] = waiting;
  send({{"method", "_skink/task"},
       {"params", {{"sessionId", key}, {"task", task}}}});
}

// Replays one session's task log as standard ACP session/updates only, in
// the order the log recorded them: never chats.json turns, which are the
// model's own, separate history. A tool's status is folded to whatever is
// latest known by the end of the log: a still-open tool_call carries that
// status alone; a resolved one gets a matching tool_call_update, tagged with
// the permission's outcome when one was asked.
void Session::replayTask(const string &key) {
  auto &chat = live.at(key);
  auto events = chat.task.readEvents();
  map<string, string> latestStatus, toolRequest, requestOutcome;
  for (auto &e : events) {
    const string type = e.at("type");
    if (type == "tool_status")
      latestStatus[e.at("toolCallId")] = e.at("status");
    else if (type == "permission_open")
      toolRequest[e.at("toolCallId")] = e.at("requestId");
    else if (type == "permission_close")
      requestOutcome[e.at("requestId")] = e.at("outcome");
  }
  for (auto &e : events) {
    const string type = e.at("type");
    if (type == "turn_start")
      update("user_message_chunk",
            {{"content", {{"type", "text"}, {"text", e.value("question", "")}}}});
    else if (type == "text")
      update("agent_message_chunk",
            {{"content", {{"type", "text"}, {"text", e.value("text", "")}}}});
    else if (type == "tool_call") {
      string id = e.at("toolCallId");
      string status = latestStatus.contains(id) ? latestStatus.at(id) : "pending";
      update("tool_call", {{"toolCallId", id},
                          {"title", e.value("title", "")},
                          {"kind", e.value("kind", "other")},
                          {"status", status},
                          {"rawInput", e.value("rawInput", json::object())}});
      if (status == "completed" || status == "failed") {
        json upd = {{"toolCallId", id}, {"status", status}};
        if (toolRequest.contains(id)) {
          auto request = toolRequest.at(id);
          if (requestOutcome.contains(request))
            upd["_meta"] = {{"skink", {{"permission", requestOutcome.at(request)}}}};
        }
        update("tool_call_update", upd);
      }
    }
    // tool_status, permission_open, permission_close and turn_end have no
    // ACP update of their own: they're already folded into the tool_call
    // and tool_call_update above, and the status the caller sends next.
  }
}

// The task's status once nothing is currently running in this process: the
// outcome of its last completed turn, or idle if it never ran one. Reads
// the log straight from disk, so it works for any session, not just one
// this process currently has open. Carries the ended turn's own
// stopReason too, the same way the live turn-end push does, so a later
// replay's final _skink/task is equal to what a live client already saw.
pair<string, optional<string>> Session::idleTaskStatus(const string &key) {
  auto events = TaskLog::readEventsFor(storeRoot, key);
  for (auto it = events.rbegin(); it != events.rend(); ++it)
    if (it->at("type") == "turn_end") {
      string stopReason = it->at("stopReason").get<string>();
      return {taskStatusForStopReason(stopReason), stopReason};
    }
  return {"idle", nullopt};
}

void Session::closeInterruptedTurn(const string &key) {
  auto &chat = live.at(key);
  auto events = chat.task.readEvents();
  int turnStartIdx = -1;
  for (size_t i = 0; i < events.size(); ++i)
    if (events[i].at("type") == "turn_start")
      turnStartIdx = static_cast<int>(i);
  if (turnStartIdx < 0)
    return; // this session never started a turn
  for (size_t i = turnStartIdx + 1; i < events.size(); ++i)
    if (events[i].at("type") == "turn_end")
      return; // already closed; nothing was left running
  map<string, string> openRequests; // requestId -> toolCallId, still open
  map<string, string> toolStatus;   // toolCallId -> latest known status
  for (auto &e : events) {
    const string type = e.at("type");
    if (type == "permission_open")
      openRequests[e.at("requestId")] = e.at("toolCallId");
    else if (type == "permission_close")
      openRequests.erase(e.at("requestId").get<string>());
    else if (type == "tool_status")
      toolStatus[e.at("toolCallId")] = e.at("status");
  }
  for (auto &entry : openRequests)
    chat.task.permissionClose(entry.first, "expired");
  for (auto &entry : toolStatus)
    if (entry.second != "completed" && entry.second != "failed")
      chat.task.toolStatus(entry.first, "failed");
  chat.task.flushText();
  chat.task.turnEnd("failed");
}

void Session::openChat(Provider &provider, const json &p, bool load, json id,
                       const string &modelName) {
  string cwd = p.at("cwd");

  // A session/load for the session that is busy *in this very process* is a
  // read-only peek at its current state, never a rebind: the live chat
  // (history, endpoint, denied/recalled flags) belongs to the running
  // worker thread alone. Nothing here may touch it, and nothing here may
  // take the approval mutex, which that worker can hold for up to 90
  // seconds waiting on a permission.
  if (load && busy && p.value("sessionId", "") == sid) {
    require(live.contains(sid) && live.at(sid).cwd == cwd);
    live.at(sid).task.flushText();
    replayTask(sid);
    optional<PendingPermission> snapshot;
    {
      lock_guard guard(pendingPermissionGuard);
      snapshot = pendingPermission;
    }
    if (snapshot) {
      sendTask(sid, "waiting", nullopt,
              json{{"requestId", snapshot->requestId},
                   {"toolCallId", snapshot->toolCallId},
                   {"title", snapshot->title}});
      send(snapshot->message);
    } else {
      sendTask(sid, "running");
    }
    result(id, {{"_meta", {{"workingDir", cwd}, {"extensionResults", json::array()}}}});
    return;
  }

  auto servers = p.value("mcpServers", json::array());
  require(servers.is_array() && servers.size() <= 1);
  auto fresh = servers.empty() ? pair<string, string>{} : endpoint(servers[0]);

  string key;
  vector<common_chat_msg> restored;
  bool recalled = false;
  vector<string> guard;
  set<string> priorControlIds;
  const json *offline = nullptr;
  if (load) {
    key = p.at("sessionId");
    if (p.contains("_meta") && p.at("_meta").contains("skinkOffline")) {
      require(localTools);
      for (auto &turn : store.turns(key, cwd))
        if (turn.contains("controlId"))
          priorControlIds.insert(turn.at("controlId").get<string>());
      offline = &p.at("_meta").at("skinkOffline");
      store.importControls(key, *offline);
    }
    for (auto &turn : store.turns(key, cwd)) {
      // Replay receipts in the UI without teaching the model to imitate them.
      if (turn.contains("controlId"))
        continue;
      recalled |= turn.value("recalled", false);
      if (browserClient && recalled)
        guard.push_back(turn.at("assistant"));
      for (auto role : {"user", "assistant"}) {
        common_chat_msg message;
        message.role = role;
        message.content = turn.at(role).get<string>();
        restored.push_back(message);
      }
    }

  } else {
    key = store.create(provider.id, cwd);
  }
  live[key] = {std::move(fresh), std::move(restored), false, recalled,
              std::move(guard), cwd, provider.id};
  sid = key;
  if (load)
    live[key].task.open(storeRoot, key);
  else
    live[key].task.create(storeRoot, key, provider.id, modelName);
  if (load) {
    // No process is running this chat right now (the only live, busy case
    // returned above already): close out any turn a previous process left
    // open before replaying, so _skink/task never reports "waiting" or
    // "running" for a task nothing is actually running.
    closeInterruptedTurn(key);
    // A device-offline receipt just imported into chats.json (but not
    // already there before this call) is a real thing that happened too:
    // back it into the task log the same shape a live one gets, so a later
    // replay shows it. Skip whatever this exact session/load already
    // imported before (store.importControls() itself dedupes by UUID the
    // same way).
    if (offline)
      for (auto &item : *offline) {
        string controlId = item.at("id");
        if (priorControlIds.contains(controlId))
          continue;
        string words = item.at("words");
        string answer = ChatStore::receipt(item.at("action"));
        live[key].task.turnStart(words);
        live[key].task.text(answer);
        live[key].task.turnEnd("end_turn");
      }
    replayTask(key);
    auto [status, stopReason] = idleTaskStatus(key);
    sendTask(key, status, stopReason);
  }

  json response = {
      {"_meta", {{"workingDir", cwd}, {"extensionResults", json::array()}}}};
  if (!load)
    response["sessionId"] = sid;
  result(id, response);
}
