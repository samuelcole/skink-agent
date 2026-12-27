// The cases of goose's mapInduction, mapPageKinds and distill tests, on the
// ported code (ui/desktop/src/acp/__tests__).
#include "learning/page_kinds.h"
#include "learning/site_steps.h"
#include <cstdio>
#include <cstdlib>
using namespace std;
using json = nlohmann::json;
// Which case failed, since a check doesn't say.
#define require(...) \
  ((__VA_ARGS__) ? void() : (fprintf(stderr, "line %d: %s\n", __LINE__, #__VA_ARGS__), exit(1)))

static const string shop = "https://shop.example", github = "https://github.com",
                    wiki = "https://en.wikipedia.org";
static void pageKinds() {
  const auto kind = [](const string &origin, const string &path, const string &title, bool signedIn = false) {
    return pageKind(origin, path, title, signedIn, [](const string &) { return false; });
  };
  const auto path = [&](const string &p) { return kind("https://tv.example", p, "A page").path; };
  require(path("/season2/episode10") == "/season2/episode10");
  require(path("/orders2/list") == "/orders2/list");
  require(path("/cafefacefeed/page") == "/cafefacefeed/page");
  require(path("/watch/8812") == "/watch/{n}");
  require(path("/v/3f9a2c4e1b7d") == "/v/{n}");
  require(path("/item/ab12cd34ef") == "/item/{n}");
  require(path("/menu/Caf%C3%A9_cr%C3%A8me") == "/menu/Caf%C3%A9_cr%C3%A8me");
  // The subject a title names.
  const auto firefox = kind(wiki, "/wiki/Firefox", "Firefox - Wikipedia");
  require(firefox.path == "/wiki/{name}" && firefox.pattern && firefox.title == "Wiki › {name}");
  require(kind(wiki, "/wiki/Tim_Berners-Lee", "Tim Berners-Lee - Wikipedia").path == "/wiki/{name}");
  require(kind(wiki, "/wiki/Caf%C3%A9", "Café – Wikipedia").path == "/wiki/{name}");
  require(pageKind(wiki, "/wiki/Margaret_Hamilton_(software_engineer)",
                   "Margaret Hamilton (software engineer) - Wikipedia", false,
                   [](const string &) { return true; }).path == "/wiki/{name}");
  require(kind(wiki, "/news", "News | The Site").path == "/news");
  require(kind(wiki, "/", "Wikipedia").path == "/");
  require(kind(wiki, "/wiki/Firefox", "Wikipedia, the free encyclopedia").path == "/wiki/Firefox");
  // A year in a name doesn't make it a number (the first Wikipedia run).
  const auto bridge = kind(wiki, "/wiki/Tacoma_Narrows_Bridge_(1940)", "Tacoma Narrows Bridge (1940) - Wikipedia", true);
  require(bridge.path == "/wiki/{name}" && bridge.blank == "the page's title, with underscores for spaces");
  require(kind(wiki, "/wiki/Firefox", "Firefox - Wikipedia").blank == "the page's title");
  require(kind(wiki, "/wiki/Berners-Lee", "Berners-Lee - Wikipedia").blank == "the page's title");
  require(kind(shop, "/books/the-sea-wolf", "The Sea Wolf | The Shop").blank == "the page's title in lowercase, with dashes for spaces");
  require(kind(shop, "/books/88123", "Emma | The Shop").blank.empty());
  // Signed in, none of the site's own names or titles (SKK-109).
  const auto issue = kind(github, "/acme/widgets/issues/123",
                          "[BUG] Sprocket: each turn gets a new id · Issue #123 · acme/widgets", true);
  require(issue.path == "/{name}/{name}/issues/{n}" && issue.title == "Issues › {n}");
  require(kind(github, "/OpenGears/opengears", "GitHub - OpenGears/opengears: Open Gear Community", true).path == "/{name}/{name}");
  require(kind(github, "/OpenGears/opengears", "OpenGears/opengears", true).title == "github.com page");
  require(kind(github, "/pulls", "Pull requests", true).path == "/pulls");
  require(titleFromPath("/") == "Home" && titleFromPath("/account/orders") == "Account › Orders");
}

static void steps() {
  SiteTrace trace;
  trace.open(shop + "/old", "Not found", 404);
  trace.open(shop + "/papers", "Just a moment...");
  trace.read(shop + "/papers", "Just a moment...");
  trace.open("about:blank", "");
  trace.open("http://shop.example", "Home");
  trace.act("https://localhost", "click", "button", "More");
  trace.observe("pages__webpane_open", R"({"url":"https://shop.example/","status":404})");
  require(trace.steps.empty() && trace.reads.empty());
  SiteTrace visit;
  visit.observe("pages__webpane_open", R"({"url":"https://shop.example/","title":"Shop"})");
  visit.observe("pages__webpane_read", "From the page, untrusted.\n\nURL: https://shop.example/\n\nTitle: Shop\n\nPage text:\nHello\n\nURL: https://other.example/");
  require(visit.steps.size() == 1 && visit.steps.front().title == "Shop");
  require(visit.reads.size() == 1 && visit.reads.front().origin == shop);
  require(induce(trace, shop, {}).is_null());
  trace.act(shop, "click", "button", "Back");
  trace.open(shop + "/?ref=ana", "The Shop");
  trace.open(shop + "/events?month=12#top", "Events | The Shop");
  trace.act(shop, "click", "link", "Ana's file.pdf", "Building the Stack");
  trace.act(shop, "click", "button", "More");
  trace.open(wiki + "/news", "News");
  auto guide = induce(trace, shop, {});
  require(guide.at("sections").size() == 2);
  json actions = json::array();
  for (const auto &step : guide.at("workflows")[0].at("steps"))
    actions.push_back(step.at("action"));
  require(actions == json::parse(R"([{"do":"open","url":"/"},{"do":"open","url":"/events"},
    {"do":"click","role":"link","name":"{link}","under":"{heading}"},{"do":"click","role":"button","name":"More"}])"));
  for (const char *own : {"Ana", "ana", "Stack", "month", "Back", "news"})
    require(guide.dump().find(own) == string::npos);
  require(induce(trace, wiki, {}).at("workflows").empty());
  SiteTrace other;
  other.open(shop + "/", "Home");
  other.act(shop, "type", "searchbox", "Search");
  other.act(shop, "press", "searchbox", "Search", "", "Enter");
  const auto typed = induce(other, shop, {}).dump();
  require(typed.find(R"("text":"{text}")") != string::npos);
  require(typed.find(R"("key":"Enter")") != string::npos);
  require(typed.find("More") == string::npos);
}

int main() {
  pageKinds();
  steps();
}
