#include "agent/session.h"
#include "agent/check.h"
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;
void Session::openChat(Provider &provider, const json &p, bool load, json id) {
  string cwd = p.at("cwd");
  auto servers = p.value("mcpServers", json::array());
  require(servers.is_array() && servers.size() <= 1);
  auto fresh = servers.empty() ? pair<string, string>{} : endpoint(servers[0]);

  string key;
  vector<common_chat_msg> restored;
  bool recalled = false;
  vector<string> guard;
  if (load) {
    key = p.at("sessionId");
    if (p.contains("_meta") && p.at("_meta").contains("skinkOffline")) {
      require(localTools);
      store.turns(key, cwd);
      store.importControls(key, p.at("_meta").at("skinkOffline"));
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
  if (load) {
    for (auto &turn : store.turns(key, cwd)) {
      update("user_message_chunk",
             {{"content", {{"type", "text"}, {"text", turn.at("user")}}}});
      update("agent_message_chunk",
             {{"content", {{"type", "text"}, {"text", turn.at("assistant")}}}});
    }
  }

  json response = {
      {"_meta", {{"workingDir", cwd}, {"extensionResults", json::array()}}}};
  if (!load)
    response["sessionId"] = sid;
  result(id, response);
}
