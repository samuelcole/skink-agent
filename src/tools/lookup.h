#pragma once
#include <atomic>
#include <nlohmann/json.hpp>
#include <set>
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

// How the names of a site's tools start, or nothing for no host.
std::string siteToolStart(const std::string &host);

// What a step is called for the person watching, such as "Opening
// example.org" or "Couldn't open that page". Empty for a tool with no wording
// here. site may be empty. The status "left" is a step not taken because the
// person was using the page.
// A tool the open site offers, under the name the browser gave it.
bool isSiteTool(const std::string &name);
// Whether the browser would give a tool of the page on this host that name.
// It keeps a host's letters and digits, with "_" for what's between them.
bool siteToolFrom(const std::string &name, const std::string &host);
std::string stepText(const std::string &tool, const std::string &site,
                     const std::string &status);
// The host of an http(s) address, without "www."; empty if there is none.
std::string siteOf(const std::string &url);
// Words from a site, or an address, made safe to put inside one of Skink's
// notes and cut to `limit`: see pages.cpp.
std::string siteText(const std::string &text, size_t limit);
// "example.org/page" as "https://example.org/page". People and small models
// leave the scheme out, and the browser opens only full addresses. Spaces right
// after "https://" are taken out. Anything else that isn't plainly a site's name
// comes back unchanged.
std::string fullAddress(const std::string &url);

// For retry comparisons only. Browsers supply a slash for an empty HTTP
// path. Keep every other path, query and fragment byte intact.
inline std::string withRootPath(std::string url) {
  if (!url.starts_with("http://") && !url.starts_with("https://"))
    return url;
  const auto path = url.find_first_of("/?#", url.find("://") + 3);
  if (path == std::string::npos)
    url += '/';
  else if (url[path] != '/')
    url.insert(path, "/");
  return url;
}

// A message that begins by asking to open an address, such as "open
// example.org" or "go to https://example.org/a and tell me what it says".
struct OpenRequest {
  std::string url; // empty when the message isn't one
  bool whole = false; // nothing else was asked
};
OpenRequest openRequest(const std::string &message);

// Every web address in a message, in order, each once and as it was written,
// with https:// in front of one that has no scheme. Not email addresses.
std::vector<std::string> addressesIn(const std::string &message);
// The sites, with their ports, that a message names as addresses: "://" before
// it, a dot or a port in it, or localhost. For local ones too, which
// addressesIn() leaves out. A mail address isn't one.
void notePlaces(const std::string &message, std::set<std::string> &places);
// Whether an address is at one of those: the whole host, "www." included, and
// the port. Another host of the same site can lead somewhere else.
bool placeTyped(const std::set<std::string> &places, const std::string &url);
// An address's site, with its port unless it's the usual one.
std::string placeOf(const std::string &url);
// Adds the sites and full addresses that a page or a list of search results
// mentions, up to most new ones.
void noteSites(const std::string &text, std::set<std::string> &sites,
               std::size_t most);
// The address to open when the model asks for url. A model writes an address
// out again and can get it wrong, so one that the person typed is opened as
// they typed it. Correction only ever goes towards what they typed.
struct TypedAddresses {
  std::vector<std::string> now;     // in the message being answered
  std::vector<std::string> earlier; // in this task's messages, oldest first
  std::vector<std::string> opened;  // of now, those tried already
};
// What the person typed, where addressesIn() may have cut it wrong: the model's
// own address, if the message has it letter for letter and the two begin alike.
// Scripts without spaces can put a word right after an address, and only the
// model can tell that from a longer address.
std::string typedCopy(const std::string &message, const std::string &url,
                      const std::string &typed);
// guided: url is a search from the guide the model was shown for that very site.
// Naming the site doesn't turn it into the front page. A page typed there does.
std::string asTyped(const std::string &url, const TypedAddresses &typed,
                    const std::set<std::string> &seen, bool guided = false);
