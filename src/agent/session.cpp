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
  if (load) {
    key = p.at("sessionId");
    for (auto &turn : store.turns(key, cwd)) {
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
  live[key] = {std::move(fresh), std::move(restored)};
  sid = key;
  for (auto &msg : live.at(key).history)
    update(msg.role == "user" ? "user_message_chunk" : "agent_message_chunk",
           {{"content", {{"type", "text"}, {"text", msg.content}}}});
  json response = {
      {"_meta", {{"workingDir", cwd}, {"extensionResults", json::array()}}}};
  if (!load)
    response["sessionId"] = sid;
  result(id, response);
}
