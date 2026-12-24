#pragma once
#include <atomic>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Looking things up on the web: the search the agent brings itself, and the
// words for it. Kept here, not in a UI, so every UI that can show a page gets
// the same behavior.

inline constexpr const char *kSearchTool = "pages__web_search";

// The tool as the model sees it. Offered only when the UI can open a page and
// has no search of its own.
nlohmann::json searchTool();

struct SearchResult {
  bool failed;
  std::string text;
};
// Sends the query, and nothing else about the chat, to Keenable's public
// endpoint. Throws only when stopped.
SearchResult searchWeb(const nlohmann::json &args, const std::atomic_bool &stop);
// The provider's reply reduced to pages the agent can open and cite.
nlohmann::json searchResults(const nlohmann::json &body, size_t limit);

// Such as "Tuesday, December 22, 2026", in the computer's own time zone.
std::string today();
std::string tomorrow();

// What a step is called for the person watching, such as "Opening
// example.org" or "Couldn't open that page". Empty for a tool with no wording
// here. site may be empty.
std::string stepText(const std::string &tool, const std::string &site,
                     const std::string &status);
// The host of an http(s) address, without "www."; empty if there is none.
std::string siteOf(const std::string &url);
// "example.org/page" as "https://example.org/page". People and small models
// leave the scheme out, and the browser opens only full addresses. Anything
// that isn't plainly a site's name comes back unchanged.
std::string fullAddress(const std::string &url);

// A message that begins by asking to open an address, such as "open
// example.org" or "go to https://example.org/a and tell me what it says".
struct OpenRequest {
  std::string url; // empty when the message isn't one
  bool whole = false; // nothing else was asked
};
OpenRequest openRequest(const std::string &message);

// The words of a question that are nowhere in a page's text, in any language:
// compared as written, with no list of which words matter. In writing without
// spaces, the stretches that share no two characters in a row with the page.
// Addresses are left out. Only words the answer uses too are given. Empty when
// nothing was read.
std::vector<std::string> missingWords(const std::string &question,
                                      const std::string &page,
                                      const std::string &answer);
// Hands those words to the model with its unseen answer, to look at it again.
std::string lookAgain(const std::vector<std::string> &missing);
