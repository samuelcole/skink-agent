#pragma once
#include "providers/provider.h"
#include "storage/store.h"
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>

class Session {
  using json = nlohmann::json;

public:
  void start(const std::string &source, const std::string &root, bool gecko);

private:
  std::string sid;
  std::atomic_bool stopped{false}, busy{false};
  std::mutex output, approval;
  std::condition_variable changed;
  std::string pending;
  std::optional<bool> decision;
  int serial = 0;
  json catalog;
  bool localTools = false;
  std::string effectFailure;
  static bool siteTool(const std::string &name);
  ChatStore store;
  struct LiveChat {
    std::pair<std::string, std::string> endpoint;
    std::vector<common_chat_msg> history;
    bool denied = false;
  };
  // The UI can return to an already mounted editor without another
  // session/load. One prompt runs at a time. Only a successful load or new can
  // bind a chat.
  std::map<std::string, LiveChat> live;

  void send(json msg);
  void result(json id, json body = json::object());
  void errorReply(json id, int code);
  void update(std::string type, json data);
  void serve(Provider *provider, const std::string &modelName);
  void openChat(Provider &provider, const json &p, bool load, json id);
  void run(Provider &provider, json id, std::string question,
           std::string visible, std::string recall);
  void stop();
  json mcp(std::string method, json params);
  json tools();
  bool approve(json tool);
  struct Page;
  std::unique_ptr<agent_cpp::Tool> page(json definition);
  std::string execute(const std::string &name, const json &args);
  static std::pair<std::string, std::string> endpoint(const json &server);
};
