#include "passage.h"
#include "tools/lookup.h"
#include "tools/tool_context.h"
using namespace std;
using json = nlohmann::json;

namespace {
// Everything between "://" and the real path; unlike siteOf, a backslash
// doesn't end it here, so one can be found instead of hidden.
string authorityOf(const string &url) {
  const auto start = url.find("://");
  if (start == string::npos)
    return {};
  const auto from = start + 3;
  const auto end = url.find_first_of("/?#", from);
  return end == string::npos ? url.substr(from) : url.substr(from, end - from);
}

// Could point somewhere else once the address is reopened.
bool confusable(const string &authority) {
  for (unsigned char c : authority)
    if (c == '\\' || c == '%' || c == 0x7f || c <= ' ')
      return true;
  return false;
}
} // namespace

optional<string> passage::sanitizeUrl(const string &url) {
  if (url.size() > kMaxUrl || siteOf(url).empty())
    return nullopt;
  const auto authority = authorityOf(url);
  if (confusable(authority) || authority.find('@') != string::npos)
    return nullopt; // confusable, or a user name and password
  const auto schemeEnd = url.find("://");
  const string scheme = url.substr(0, schemeEnd);
  const string rest = url.substr(schemeEnd + 3);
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
  // A model can copy Skink's marks for what it left out. They aren't the page's.
  for (const string_view mark :
       {excerpt_detail::kGapMarker, excerpt_detail::kOmittedMarker})
    if (text.find(mark.substr(mark.find('['))) != string::npos)
      return nullopt;
  json out = {{"text", text}};

  optional<string> hostFromUrl;
  if (raw.contains("url") && raw.at("url").is_string()) {
    const string url = raw.at("url").get<string>();
    if (!confusable(authorityOf(url)))
      if (const string site = siteOf(url);
          !site.empty() && site.size() <= kMaxSite)
        hostFromUrl = site;
  }
  if (hostFromUrl) {
    out["site"] = *hostFromUrl; // url's own host wins over a stored one
  } else if (!raw.contains("url") && raw.contains("site") && raw.at("site").is_string()) {
    if (const string site = raw.at("site").get<string>();
        !site.empty() && site.size() <= kMaxSite)
      out["site"] = site;
  }

  if (raw.contains("url") && raw.at("url").is_string())
    if (auto kept = sanitizeUrl(raw.at("url").get<string>()))
      out["url"] = *kept;
  return out;
}
