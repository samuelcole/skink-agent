#include "agent/check.h"
#include "agent/session.h"
#include "net/http.h"
#include <regex>
using namespace std;
using json = nlohmann::json;

// A linked site's MCP App calls back through the browser's pages server. The
// browser names the site's extension and checks it against the live relay;
// the agent only shapes requests and never widens them.
namespace {
const string linked = "linked__";
bool extensionName(const string &name) {
  static const regex key("site_[a-z0-9_-]{1,200}");
  return regex_match(name, key);
}
bool toolName(const string &name) {
  static const regex tool("[A-Za-z0-9_-]{1,48}");
  return regex_match(name, tool);
}
bool resourceUri(const string &uri) {
  return uri.starts_with("ui://") && uri.size() > 5 && uri.size() <= 2048 &&
         none_of(uri.begin(), uri.end(),
                 [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}
} // namespace

optional<Session::FrameRoute> Session::frameRoute(const json &tool) {
  try {
    const auto &frame = tool.at("_meta").at("skink/frame");
    FrameRoute route{frame.at("extension").get<string>(), ""};
    if (!extensionName(route.extension))
      return nullopt;
    if (frame.contains("resourceUri")) {
      route.resourceUri = frame.at("resourceUri").get<string>();
      if (!resourceUri(route.resourceUri))
        route.resourceUri.clear();
    }
    return route;
  } catch (...) {
    return nullopt;
  }
}

void Session::frame(json id, const string &method, const json &p) {
  require(browserClient);
  const auto endpoint = live.at(p.at("sessionId").get<string>()).endpoint;
  json params = json::object();
  string extension;
  // A frame's tools/list names no extension; `true` still tells the
  // browser it's a frame's, not the model's.
  if (method != "tools/list") {
    extension = p.at("extensionName");
    require(extensionName(extension));
    params["_meta"] = {{"skink/frame", extension}};
  } else {
    params["_meta"] = {{"skink/frame", true}};
  }
  if (method == "tools/call") {
    string name = p.at("name");
    require(name.starts_with(extension + "__"));
    string tool = name.substr(extension.size() + 2);
    require(toolName(tool));
    json arguments = p.value("arguments", json::object());
    require(arguments.is_object());
    params["name"] = linked + tool;
    params["arguments"] = std::move(arguments);
  } else if (method == "resources/read") {
    string uri = p.at("uri");
    require(resourceUri(uri));
    params["uri"] = uri;
  } else {
    require(method == "tools/list");
  }
  if (endpoint.first.empty()) {
    require(method == "tools/list");
    result(id, {{"tools", json::array()}});
    return;
  }
  erase_if(frames, [](FrameCall &call) {
    if (!*call.done)
      return false;
    call.worker.join();
    return true;
  });
  require(frames.size() < 8);
  // A thread that can't be stored would end the process.
  frames.reserve(frames.size() + 1);
  auto done = make_shared<atomic_bool>(false);
  frames.push_back({thread([this, id, method, params, endpoint, done] {
                      static atomic_int serial{0};
                      const string key = "frame-" + to_string(++serial);
                      try {
                        auto reply = json::parse(postJson(
                            endpoint.first, endpoint.second,
                            {{"jsonrpc", "2.0"},
                             {"id", key},
                             {"method", method},
                             {"params", params}},
                            &framesStopped));
                        require(reply.at("id") == key);
                        result(id, frameReply(method, params,
                                              reply.at("result")));
                      } catch (...) {
                        if (method == "tools/call")
                          try {
                            postJson(endpoint.first, endpoint.second,
                                     {{"jsonrpc", "2.0"},
                                      {"method", "notifications/cancelled"},
                                      {"params", {{"requestId", key}}}},
                                     nullptr);
                          } catch (...) {
                          }
                        try {
                          errorReply(id, -32603);
                        } catch (...) {
                        }
                      }
                      *done = true;
                    }),
                    done});
}

json Session::frameReply(const string &method, const json &params,
                         const json &r) {
  if (method == "tools/list") {
    json tools = json::array();
    for (auto &t : r.at("tools")) {
      string name = t.at("name");
      auto route = frameRoute(t);
      if (!route || !name.starts_with(linked) ||
          !toolName(name.substr(linked.size())))
        continue;
      tools.push_back(
          {{"name", route->extension + "__" + name.substr(linked.size())},
           {"description", t.value("description", "")},
           {"parameters", json::array()},
           {"inputSchema",
            t.value("inputSchema", json{{"type", "object"}})}});
    }
    return {{"tools", tools}};
  }
  if (method == "tools/call") {
    // The site's own `_meta` stays out: only the browser routes a frame.
    require(r.at("content").is_array());
    json body = {{"content", r.at("content")},
                 {"isError", r.value("isError", false)}};
    if (r.contains("structuredContent") && r.at("structuredContent").is_object())
      body["structuredContent"] = r.at("structuredContent");
    return body;
  }
  json contents = json::array();
  for (auto &item : r.at("contents"))
    if (item.is_object() && item.value("uri", json()) == params.at("uri"))
      contents.push_back(item);
  require(!contents.empty());
  return {{"result", {{"contents", contents}}}};
}

void Session::stopFrames() {
  framesStopped = true;
  for (auto &call : frames)
    call.worker.join();
  frames.clear();
}
