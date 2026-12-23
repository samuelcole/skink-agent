#include "passage.h"
#include "tools/lookup.h"
using namespace std;
using json = nlohmann::json;

optional<string> passage::sanitizeUrl(const string &url) {
  if (url.size() > kMaxUrl || siteOf(url).empty())
    return nullopt;
  const auto schemeEnd = url.find("://");
  const string scheme = url.substr(0, schemeEnd);
  const string rest = url.substr(schemeEnd + 3);
  const auto pathStart = rest.find_first_of("/?#");
  const string authority = pathStart == string::npos ? rest : rest.substr(0, pathStart);
  for (unsigned char c : authority)
    if (c == '\\' || c < 0x20 || c == 0x7f)
      return nullopt; // could point somewhere else once reopened
  if (authority.find('@') != string::npos)
    return nullopt; // a user name or password
  const auto hash = rest.find('#');
  const string kept = hash == string::npos ? rest : rest.substr(0, hash);
  if (kept.find('?') != string::npos)
    return nullopt; // a query string
  const string result = scheme + "://" + kept;
  return result.size() > kMaxUrl ? nullopt : optional<string>(result);
}

optional<json> passage::sanitize(const json &raw) {
  if (!raw.is_object() || !raw.contains("text") || !raw.at("text").is_string())
    return nullopt;
  const string text = raw.at("text").get<string>();
  if (text.empty() || text.size() > kMaxText)
    return nullopt;
  json out = {{"text", text}};
  if (raw.contains("site") && raw.at("site").is_string()) {
    const string site = raw.at("site").get<string>();
    if (!site.empty() && site.size() <= kMaxSite)
      out["site"] = site;
  } else if (raw.contains("url") && raw.at("url").is_string()) {
    if (const auto site = siteOf(raw.at("url").get<string>());
        !site.empty() && site.size() <= kMaxSite)
      out["site"] = site;
  }
  if (raw.contains("url") && raw.at("url").is_string())
    if (auto kept = sanitizeUrl(raw.at("url").get<string>()))
      out["url"] = *kept;
  return out;
}
