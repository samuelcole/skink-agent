#pragma once
#include "memory/service.h"
#include "platform/platform.h"
#include "providers/provider.h"
#include "storage/permissions.h"
#include "storage/preferences.h"
#include "storage/store.h"
#include "storage/tasks.h"
#include "tools/tool_context.h"
#include <condition_variable>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

class Session {
  using json = nlohmann::json;

public:
  void start(const std::string &source, const std::string &root, bool gecko);

private:
  std::string sid;
  std::atomic_bool stopped{false}, busy{false};
  std::mutex output, approval, memoryAccess;
  std::condition_variable changed;
  std::string pending;
  std::optional<bool> decision;
  int serial = 0;
  json catalog;
  bool localTools = false;
  bool localTurn = false;
  std::string storeRoot;
  std::unique_ptr<Provider> alternateLocal;
  bool browserClient = false, memoryEnabled = false;
  std::unique_ptr<MemoryService> memory;
  MemoryService &service(Provider &provider);
  void openMemory(const Provider &provider);
  json memoryControl(Provider &provider, const json &params);
  std::string recallTurn(Provider &provider, const std::string &text);
  void retainTurn(Provider &provider, const std::string &text);
  Permissions permissions;
  Preferences preferences;
  bool browserApprovals = false;
  std::string terminalReply;
  std::string lastToolName;
  void record(const std::string &visible, const std::string &note);
  ReaderOutcome reader;
  struct Preview {
    std::string token, session;
    json catalog;
    std::vector<common_chat_msg> messages;
    std::future<common_chat_msg> generation;
  };
  std::optional<Preview> preview;
  std::string catalogSession;
  std::string quickControl;
  std::string hint() const;
  std::string instructions() const;
  void anticipate(Provider &, const json &);
  void discardPreview();
  static bool siteTool(const std::string &name);
  ChatStore store;
  struct LiveChat {
    std::pair<std::string, std::string> endpoint;
    std::vector<common_chat_msg> history;
    bool denied = false;
    bool recalled = false;
    std::vector<std::string> restoreGuard;
    std::string cwd, lastProvider;
    // The agent's own durable record of this task, replayed to any client
    // that loads this session, mid-turn or after a restart. Never consulted
    // for model history.
    TaskLog task;
  };
  // The UI can return to an already mounted editor without another
  // session/load. One prompt runs at a time. Only a successful load or new can
  // bind a chat.
  std::map<std::string, LiveChat> live;

  // The permission currently awaiting an answer, if any, published outside
  // the approval mutex (which approve() holds for up to 90 seconds) so a
  // concurrent mid-turn session/load can read it without ever waiting on a
  // pending permission.
  std::mutex pendingPermissionGuard;
  struct PendingPermission {
    std::string requestId, toolCallId, title;
    json message;
  };
  std::optional<PendingPermission> pendingPermission;

  void sendTask(const std::string &key, const std::string &status,
               const std::optional<std::string> &stopReason = std::nullopt,
               const json &waiting = nullptr);
  void replayTask(const std::string &key);
  std::string idleTaskStatus(const std::string &key);
  static std::string taskStatusForStopReason(const std::string &stopReason);

  void send(json msg);
  void result(json id, json body = json::object());
  void errorReply(json id, int code, json data = nullptr);
  static json memoryErrorData(const MemoryRefusal &refusal);
  void update(std::string type, json data);
  void serve(Provider *provider, const std::string &modelName);
  void openChat(Provider &provider, const json &p, bool load, json id,
               const std::string &modelName);
  void run(Provider &provider, json id, std::string question,
           std::string visible, std::string recall, bool typed);
  void stop();
  void registerRecall(const std::vector<std::string> &contents,
                      const json &receipts = json::array());
  json mcp(std::string method, json params);
  json tools();
  bool approve(json tool);
  struct Page;
  std::unique_ptr<agent_cpp::Tool> page(json definition);
  std::string execute(const std::string &name, const json &args);
  struct FrameRoute {
    std::string extension, resourceUri;
  };
  static std::optional<FrameRoute> frameRoute(const json &tool);
  struct FrameCall {
    std::thread worker;
    std::shared_ptr<std::atomic_bool> done;
  };
  std::vector<FrameCall> frames;
  std::atomic_bool framesStopped{false};
  void frame(json id, const std::string &method, const json &params);
  static json frameReply(const std::string &method, const json &params,
                         const json &result);
  void stopFrames();
  static std::pair<std::string, std::string> endpoint(const json &server);
};
