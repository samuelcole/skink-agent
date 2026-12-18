#include "agent/check.h"
#include "agent/session.h"
#include "net/http.h"
#include "tool_context.h"
#include <regex>
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;
const string searchName = "pages__tale_fyi_page__search_tales";
json Session::mcp(string method, json params) {
  const auto &[pageUrl, pageAuth] = live.at(sid).endpoint;
  string key = "page-" + to_string(++serial);
  try {
    auto reply = json::parse(postJson(pageUrl, pageAuth,
                                      {{"jsonrpc", "2.0"},
                                       {"id", key},
                                       {"method", method},
                                       {"params", params}},
                                      &stopped));
    require(reply.at("id") == key);
    return reply.at("result");
  } catch (...) {
    if (method == "tools/call")
      postJson(pageUrl, pageAuth,
               {{"jsonrpc", "2.0"},
                {"method", "notifications/cancelled"},
                {"params", {{"requestId", key}}}},
               nullptr);
    throw;
  }
}
bool Session::siteTool(const string &name) {
  static const regex page("pages__[a-zA-Z0-9_-]+_page__[a-zA-Z0-9_-]+");
  return regex_match(name, page);
}
json Session::tools() {
  json list = json::array();
  if (live.at(sid).endpoint.first.empty())
    return list;
  auto available = mcp("tools/list", json::object()).at("tools");
  for (auto &t : available) {
    auto name = "pages__" + t.at("name").get<string>();
    if (name == "pages__webpane_open" || name == "pages__webpane_read" ||
        name == "pages__webpane_snapshot" || name == "pages__webpane_act" ||
        name == "pages__set_site_level" || name == "pages__webpane_point" ||
        name == "pages__webpane_close" || name == "pages__web_search" ||
        name == "pages__webpane_tool_save" ||
        name == "pages__webpane_tool_list" ||
        name == "pages__webpane_tool_run" ||
        name.starts_with("pages__linked__") || name == searchName ||
        (localTools && (siteTool(name) || name == "pages__browser_control" ||
                        name == "pages__browser_choose"))) {
      t["name"] = name;
      list.push_back(t);
    }
  }
  return list;
}
bool Session::approve(json tool) {
  unique_lock lock(approval);
  pending = "approval-" + to_string(++serial);
  decision.reset();
  json options = json::array(
      {{{"optionId", "allow"}, {"name", "Allow once"}, {"kind", "allow_once"}},
       {{"optionId", "deny"}, {"name", "Deny"}, {"kind", "reject_once"}}});
  send({{"method", "session/request_permission"},
        {"id", pending},
        {"params",
         {{"sessionId", sid}, {"toolCall", tool}, {"options", options}}}});
  changed.wait_for(lock, chrono::seconds(90),
                   [this] { return stopped || decision.has_value(); });
  pending.clear();
  return !stopped && decision.value_or(false);
}
struct Session::Page : Tool {
  json def;
  Session &session;
  Page(Session &session, json t) : def(std::move(t)), session(session) {}
  string get_name() const override { return def.at("name"); }
  common_chat_tool get_definition() const override {
    return {get_name(), def.value("description", ""),
            def.at("inputSchema").dump()};
  }

  string execute(const json &args) override {
    return session.execute(get_name(), args);
  }
};
unique_ptr<Tool> Session::page(json definition) {
  return make_unique<Page>(*this, std::move(definition));
}
string Session::execute(const string &name, const json &args) {
  require(!stopped && args.is_object());
  string key = "tool-" + to_string(++serial);
  json call = {{"toolCallId", key},
               {"title", name},
               {"kind", "other"},
               {"status", "pending"},
               {"rawInput", args}};
  update("tool_call", call);
  string text;
  bool failed = true;
  try {
    if (!effectFailure.empty()) {
      text = effectFailure;
    } else if (live.at(sid).denied ||
               ((siteTool(name) || (!browserClient && live.at(sid).recalled)) &&
                !approve(call))) {
      live.at(sid).denied = true;
      text = "Denied. Do not retry.";
    } else {
      auto r =
          mcp("tools/call", {{"name", name.substr(7)}, {"arguments", args}});
      failed = r.value("isError", false);
      for (auto &part : r.at("content"))
        text += part.at("text").get<string>();
    }
  } catch (...) {
    update("tool_call_update", {{"toolCallId", key}, {"status", "failed"}});
    throw;
  }
  update("tool_call_update",
         {{"toolCallId", key},
          {"status", failed ? "failed" : "completed"},
          {"content",
           json::array({{{"type", "content"},
                         {"content", {{"type", "text"}, {"text", text}}}}})}});
  // A refused or unverified action is terminal. The local model may
  // otherwise announce success or repeat the action after cancellation.
  if (localTools && failed &&
      (name == "pages__browser_control" || name == "pages__browser_choose")) {
    effectFailure =
        text.empty() ? "The browser could not complete that action." : text;
  } else if (localTools && failed &&
             (name.ends_with("_page__play") || name.ends_with("_page__pause") ||
              name.ends_with("_page__go_to"))) {
    effectFailure = text == "Stopped" ? "Stopped."
                                      : "I couldn't verify that action. "
                                        "Check the page before trying again.";
  }
  catalog = tools();
  return localTools ? toolContext(name, text) : text;
}
pair<string, string> Session::endpoint(const json &server) {
  require(server.at("name") == "pages");
  string url = server.at("url");
  require(regex_match(url, regex(R"(http://127\.0\.0\.1:[0-9]{1,5}/mcp)")));
  auto headers = server.at("headers");
  require(headers.size() == 1 && headers.at(0).at("name") == "Authorization");
  string auth = headers.at(0).at("value");
  require(auth.starts_with("Bearer ") &&
          auth.find_first_of("\r\n") == string::npos);
  return {url, auth};
}
