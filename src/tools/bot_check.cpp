#include "bot_check.h"
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
using namespace std;
using json = nlohmann::json;

bool isBotCheck(const string &url, const string &title) {
  // Anchored at the start, so an article about CAPTCHAs isn't taken for one.
  static const regex titles(
      "(just a moment|one more step|attention required|"
      "pardon our interruption|"
      "verify(ing)? (that )?(you are|you're|you\xe2\x80\x99re) (a )?human|"
      "verify(ing)? your browser|"
      "checking (your browser|if the site connection is secure)|"
      "are you a (robot|human)|"
      "(human verification|security check|bot check|captcha|recaptcha)\\b|"
      "ddos-guard)",
      regex::icase);
  // Long input can exhaust the stack in some regex implementations.
  const auto start = min(title.find_first_not_of(" \t\r\n"), title.size());
  const string words = title.substr(start, 200);
  if (regex_search(words, titles, regex_constants::match_continuous))
    return true;
  const auto scheme = url.find("://");
  if (scheme == string::npos)
    return false;
  const auto end = min(url.find('#'), url.size());
  const auto query = min(url.find('?'), end);
  const auto slash = min(url.find('/', scheme + 3), query);
  string path = url.substr(slash, query - slash);
  for (auto &c : path)
    if (c >= 'A' && c <= 'Z')
      c += 32;
  if (path.starts_with("/sorry/"))
    return true;
  path += "/";
  for (auto part : {"/challenge/", "/captcha/", "/cdn-cgi/challenge-platform/"})
    if (path.find(part) != string::npos)
      return true;
  const string params =
      "&" + (query < end ? url.substr(query + 1, end - query - 1) : "") + "&";
  return params.find("&__cf_chl_rt_tk=") != string::npos ||
         params.find("&__cf_chl_rt_tk&") != string::npos;
}

optional<bool> showsBotCheck(const string &tool, const string &result,
                             const string &savedPage) {
  if (!savedPage.empty()) {
    const auto page = json::parse(savedPage, nullptr, false);
    if (page.is_object() && page.contains("url") && page.at("url").is_string() &&
        page.contains("title") && page.at("title").is_string())
      return isBotCheck(page.at("url"), page.at("title"));
    return nullopt;
  }
  if (tool != "pages__webpane_open" && tool != "pages__webpane_read" &&
      tool != "pages__webpane_snapshot" && tool != "pages__webpane_act")
    return nullopt;
  // Opening a page answers with JSON, and may add the page's text after it.
  for (const auto &part : {result, result.substr(0, result.find("\n\n"))}) {
    const auto page = json::parse(part, nullptr, false);
    if (!page.is_object() || !page.contains("url") || !page.at("url").is_string())
      continue;
    const bool titled = page.contains("title") && page.at("title").is_string();
    const bool check = isBotCheck(
        page.at("url"), titled ? page.at("title").get<string>() : "");
    // An address that failed to open is reported with a note and no title,
    // and the pane still shows whatever it did before.
    if (!titled && (!check || page.contains("note")))
      return nullopt;
    return check;
  }
  // Reading one answers with labelled lines, above anything the page wrote.
  istringstream lines(result);
  string line, url;
  for (int i = 0; i < 12 && getline(lines, line); ++i) {
    if (url.empty() && line.starts_with("URL: "))
      url = line.substr(5);
    else if (!url.empty() && line.starts_with("Title: "))
      return isBotCheck(url, line.substr(7));
  }
  return nullopt;
}

string botCheckMovedOnReply(const string &toolAnswer) {
  return (toolAnswer.empty() ? "" : toolAnswer + "\n\n") +
         "The page changed. Read it with pages__webpane_read to see what it shows now.";
}

bool actsOnPage(const string &tool) {
  return tool == "pages__webpane_act" || tool == "pages__webpane_tool_run" ||
         tool == "pages__browser_choose" ||
         (tool.starts_with("pages__") && tool.find("_page__") != string::npos);
}
