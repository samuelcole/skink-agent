#pragma once
#include <functional>
#include <string>

// A learned guide says what kinds of page a site has ("an issue", at
// /{name}/{name}/issues/{n}), not which pages the user happened to open. A
// page's address and title name its subject: an issue, a repository, a book.
// Kept, they'd make the guide a list of places the user went.
//
// So a numbered or id-like part of an address always becomes {n}. On a site
// that may be signed in, a part also becomes {name} unless the site publishes
// it as one of its own words, or it's a plain lowercase word that the title
// doesn't use as part of a name such as "owner/repo". A part that spells out
// the subject the title names, as an article's name under /wiki does, becomes
// {name} on any site. What it can't catch: a user's own name in an address,
// written as a plain lowercase word with nothing beside it in the title.
//
// From goose's ui/desktop/src/acp/pageKinds.ts (SKK-109), but for two things:
// the title is asked before the digits, so that "Tacoma_Narrows_Bridge_(1940)"
// is a name; and `blank`.
struct PageKind {
  std::string path;
  bool pattern = false;
  std::string title;
  // What goes in {name}, when the page's title shows it: "the page's title,
  // with underscores for spaces". Otherwise empty.
  std::string blank;
};
PageKind pageKind(const std::string &origin, const std::string &path,
                  const std::string &title, bool signedIn,
                  const std::function<bool(const std::string &)> &siteWords);

// "/events/this-week" as "Events › This week". A page's own title can say
// whose it is ("Ana's orders"), and a guide may go to a stranger.
std::string titleFromPath(const std::string &path);
