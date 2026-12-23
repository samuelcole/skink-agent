#include "permissions.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <algorithm>
#include <fstream>
#include <optional>
#include <regex>
using namespace std;
using json = nlohmann::json;

void Permissions::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "permissions" / "grants.json";
}

json Permissions::read() const {
  if (!filesystem::exists(file))
    return {{"version", 1},
            {"revision", 0},
            {"access", json::array()},
            {"acting", json::object()},
            {"tools", json::object()}};
  require(filesystem::file_size(file) <= 4 * 1024 * 1024);
  auto policy = json::parse(ifstream(file));
  require(policy.at("version") == 1 &&
          policy.at("revision").is_number_unsigned() &&
          policy.at("access").is_array() && policy.at("acting").is_object() &&
          policy.at("tools").is_object());
  return policy;
}

// Only the short-lived settings process writes. Keep a separate lock so
// changing a grant doesn't require shutting down the chat provider.
json Permissions::replace(const json &request) const {
  lockStore(file.parent_path());
  auto policy = read();
  require(request.at("revision") == policy.at("revision"));
  const auto previous = policy.at("access");
  for (auto key : {"access", "acting", "tools"}) {
    if (!request.contains(key))
      continue;
    require(request.at(key).type() == policy.at(key).type());
    policy[key] = request.at(key);
  }
  const auto &access = policy.at("access");
  for (const auto &entry : previous) {
    const auto origin = entry.get<string>();
    if (find(access.begin(), access.end(), entry) != access.end() ||
        !policy["tools"].contains(origin))
      continue;
    auto &grants = policy["tools"][origin];
    for (auto it = grants.begin(); it != grants.end();) {
      if (it.key().starts_with("page:"))
        it = grants.erase(it);
      else
        ++it;
    }
    if (grants.empty())
      policy["tools"].erase(origin);
  }
  policy["revision"] = policy.at("revision").get<uint64_t>() + 1;
  auto data = policy.dump();
  require(data.size() <= 4 * 1024 * 1024);
  saveStore(file, data);
  return {{"revision", policy.at("revision")}};
}

Permissions::Decision Permissions::decide(const json &tool) const {
  // Only a host that binds the listed descriptor to the live document can
  // supply this identity. Never derive an origin from an exposed tool name.
  if (!tool.contains("_meta") || !tool["_meta"].contains("skink"))
    return Decision::Ask;
  const auto &identity = tool.at("_meta").at("skink");
  if (!identity.is_object() || !identity.contains("origin") ||
      !identity.at("origin").is_string() || !identity.contains("tool") ||
      !identity.at("tool").is_string() || !identity.contains("documentBound") ||
      identity.at("documentBound") != true)
    return Decision::Ask;
  const string origin = identity.at("origin"), name = identity.at("tool");
  if (!regex_match(origin, regex(R"(https?://[a-z0-9.-]+(:[0-9]{1,5})?)")) ||
      !regex_match(name, regex("[a-zA-Z0-9_-]{1,128}")) ||
      !tool.at("name").get<string>().ends_with("_page__" + name))
    return Decision::Ask;
  auto policy = read();
  const auto &access = policy.at("access");
  bool known = find(access.begin(), access.end(), origin) != access.end();
  const auto annotations = tool.value("annotations", json::object());
  bool routine = annotations.is_object() &&
                 annotations.contains("destructiveHint") &&
                 annotations["destructiveHint"] == false;
  if (annotations.is_object() && annotations.contains("readOnlyHint") &&
      annotations["readOnlyHint"] == true &&
      (routine || !annotations.contains("destructiveHint")))
    return known ? Decision::Allow : Decision::Ask;
  const auto &acting = policy.at("acting");
  auto sites = acting.value("origins", json::object());
  auto site = sites.value(origin, json::object());
  auto limit = site.value("ceiling", acting.value("ceiling", 3));
  if (limit != 3 && limit != 4)
    return Decision::Refuse;
  if (!known || !routine)
    return Decision::Ask;
  if (limit == 4 && site.value("useAsDefault", false))
    return Decision::Allow;
  auto grants = policy.at("tools").value(origin, json::object());
  auto key = "page:" + name;
  if (!grants.contains(key))
    return Decision::Ask;
  return json::parse(grants.at(key).get<string>()) ==
                 json::array({tool.at("description"), tool.at("inputSchema"),
                              annotations})
             ? Decision::Allow
             : Decision::Ask;
}

Permissions::Acting Permissions::acting(const string &origin) const {
  const auto policy = read();
  const auto &overall = policy.at("acting");
  const auto limitIn = [](const json &settings) -> optional<ActingLevel> {
    const auto it = settings.find("ceiling");
    if (it == settings.end() || !it->is_number_integer())
      return nullopt;
    // 2 was a level for pointing, which guiding took in.
    return *it == 1 || *it == 2 ? optional(ActingLevel::Guide)
           : *it == 3           ? optional(ActingLevel::WithOk)
           : *it == 4           ? optional(ActingLevel::OnOwn)
                                : nullopt;
  };
  const auto asks = [](const json &settings) {
    const auto it = settings.find("askBeforeRaising");
    return it == settings.end() || *it != false;
  };
  Acting result;
  result.limit = limitIn(overall).value_or(ActingLevel::WithOk);
  result.askBeforeRaising = asks(overall);
  bool startsAtLimit = false;
  if (const auto sites = overall.find("origins"); sites != overall.end()) {
    const json site = !sites->is_object()       ? json()
                      : sites->contains(origin) ? sites->at(origin)
                                                : json::object();
    if (!site.is_object()) {
      // Something was saved, but not what. Never read it as the most.
      result.limit = min(result.limit, ActingLevel::WithOk);
      result.askBeforeRaising = true;
    } else if (!site.empty()) {
      result.limit = limitIn(site).value_or(
          min(result.limit, ActingLevel::WithOk));
      result.askBeforeRaising = asks(site);
      const auto it = site.find("useAsDefault");
      startsAtLimit = it != site.end() && *it == true;
    }
  }
  result.start = startsAtLimit ? result.limit
                               : min(result.limit, ActingLevel::WithOk);
  // They chose this themselves, so there's nothing left to ask about it.
  if (result.start == ActingLevel::OnOwn)
    result.askBeforeRaising = false;
  return result;
}
