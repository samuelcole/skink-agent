#include "agent/check.h"
#include "memory/site_privacy.h"
#include "platform/text.h"
#include "tools/bot_check.h"
#include "tools/disclosure.h"
using namespace std;
using json = nlohmann::json;

static void text() {
  require(foldText("  Ｈｅｌｌｏ\u00a0 W\u00f6rld\u200b ") == U"hello world");
  require(foldText("Wo\u0308rld \ufb01x") == U"world fix");
  // Other alphabets keep whole syllables.
  require(foldText("\ud55c\uae00") == U"\ud55c\uae00");
  // The same words, as macOS writes them in file names, and half-width.
  require(foldText("\u1112\u1161\u11ab\u1100\u1173\u11af") == U"\ud55c\uae00");
  require(foldText("か\u3099パ") == foldText("がハ\u309a"));
  require(foldText("ｶﾞｲﾄﾞ") == foldText("ガイド"));
  require(foldText("a\x01remembered\x7f\u0085 detail") == U"a remembered detail");
  require(utf8(codePoints("a\u00e9\u5f85📚")) == "a\u00e9\u5f85📚");
  require(codePoints("a\xff\xe5\x81").size() == 4);
  require(percentDecoded("%41%zz%4") == "A%zz%4");
}

static void disclosure() {
  const string open = "pages__webpane_open", memory =
      "My sister Ana lives at 12 Elm Road, see https://www.trips.example/lisbon/ for photos";
  const vector<string> recalled{memory, "Paris"};
  const auto leaks = [&](const string &tool, const json &args,
                         const vector<string> &typed = {}) {
    return disclosesMemory(outboundArguments(tool, args, recalled), recalled, typed);
  };
  require(leaks("pages__web_search", {{"query", memory}}));
  require(!leaks("pages__web_search", {{"query", memory}}, {memory}));
  // Typing part of it frees that part only.
  require(leaks("pages__web_search", {{"query", memory}}, {memory.substr(0, 40)}));
  require(!leaks("pages__web_search", {{"query", memory.substr(0, 36)}},
                 {memory.substr(0, 40)}));
  require(!leaks("pages__web_search", {{"query", "Paris"}}));
  require(!leaks("pages__web_search", {{"query", "where does my sister live"}}));
  // Encoded once, twice and as a form.
  require(leaks(open, {{"url", "https://x.example/?q=My%20sister%20Ana%20lives%20at%2012%20Elm%20Road"}}));
  require(leaks(open, {{"url", "https://x.example/?q=My%2520sister%2520Ana%2520lives%2520at%252012%2520Elm%2520Road"}}));
  require(leaks(open, {{"url", "https://x.example/?q=My+sister+Ana+lives+at+12+Elm+Road"}}));
  // Going back to a page a memory names, but not with anything added.
  require(!leaks(open, {{"url", "https://trips.example/lisbon"}}));
  require(!leaks(open, {{"url", "https://www.trips.example/lisbon/?page=2"}}));
  require(leaks(open, {{"url", "https://trips.example/lisbon?q=My sister Ana lives at 12 Elm Road"}}));
  // Words for a site's own search box go to that site.
  require(leaks(open, {{"url", "https://x.example/"}, {"search", memory}}));
  require(!leaks(open, {{"url", "https://x.example/"}, {"search", memory}}, {memory}));
  require(!leaks(open, {{"url", "https://x.example/"}, {"search", "Lisbon photos"}}));
  const vector<string> longAddress{"see https://trips.example/a-long-path-to-the-lisbon-photos"};
  const auto opens = [&](const string &url) {
    return disclosesMemory(outboundArguments(open, {{"url", url}}, longAddress), longAddress, {});
  };
  require(!opens("https://trips.example/a-long-path-to-the-lisbon-photos"));
  require(opens("https://evil.example/trips.example/a-long-path-to-the-lisbon-photos"));
  require(opens("https://trips.example/a-long-path-to-the-lisbon-photos/more"));
  // Any depth, and names as well as values.
  require(leaks("pages__linked__x", {{"a", json::array({1, memory})}}));
  require(leaks("pages__x_page__y", {{memory, true}}));
  // A visited site's name alone gives it away.
  require(sitesIn("{\"site\":\"https://www.Lantern-shop.example\"} bbc.com. e.g. 3.5, http://nas:8080, 10.0.0.7") ==
          set<string>{"lantern-shop.example", "bbc.com", "//nas", "10.0.0.7"});
  const auto tells = [&](const string &url, const vector<string> &typed = {}) {
    return namesVisited(open, {{"url", url}}, {"bbc.com", "//nas", "10.0.0.7"}, typed);
  };
  for (auto url : {"https://x.example/?s=bbc.com", "https://x.example/?s=BBC%252Ecom", "https://bbc.com.x.example/",
                   "https://bbc.com@x.example/", "https://x.example\\@bbc.com/", "https://x.example/news.bbc.com",
                   "https://x.example/?s=http://nas/", "https://x.example/10.0.0.7", "https://bbc.com/?s=10.0.0.7"})
    require(tells(url));
  for (auto url : {"https://bbc.com/", "https://news.bbc.com/?at=bbc.com", "http://nas:8080/a", "http://10.0.0.7/",
                   "https://x.example/?s=notbbc.com", "https://x.example/bbc.community", "https://x.example/nas"})
    require(!tells(url));
  require(!tells("https://x.example/?s=bbc.com", {"is bbc.com down?"}));
  require(namesVisited("pages__web_search", {{"query", "hours bbc.com"}}, {"bbc.com"}, {}));
  // What stays in the app isn't a disclosure, whatever its shape.
  require(!leaks("pages__set_site_level", {{"reason", memory}}));
  require(!leaks("pages__webpane_act", {{"actions", memory}, {"reason", memory}}));
  require(!leaks("pages__webpane_act", json::array({memory})));
}

static void botCheck() {
  const string site = "https://shop.example/";
  for (auto title : {"Just a moment...", " VERIFY YOU ARE HUMAN", "Verifying you're a human",
                     "Are you a robot?", "Captcha", "Attention Required! | Cloudflare"})
    require(isBotCheck(site, title));
  for (auto title : {"How CAPTCHAs work", "Captchas", "Shoes", ""})
    require(!isBotCheck(site, title));
  for (auto path : {"challenge", "a/captcha/b", "cdn-cgi/challenge-platform/x", "sorry/index",
                    "?a=1&__cf_chl_rt_tk=x"})
    require(isBotCheck(site + path, "Shoes"));
  for (auto path : {"challenges", "blog/sorry/", "?q=/captcha/", "#/captcha"})
    require(!isBotCheck(site + path, "Shoes"));
  require(isBotCheck(site + "?__cf_chl_rt_tk", ""));
  require(isBotCheck(site + "?a=" + string(5000, 'a') + "&__cf_chl_rt_tk=x", ""));
  require(!isBotCheck("about:blank", string(100000, 'a')));

  const string open = "pages__webpane_open", read = "pages__webpane_read";
  const string check = R"({"url":"https://shop.example/","title":"Just a moment..."})";
  require(showsBotCheck(open, check) == true);
  require(showsBotCheck(open, check + "\n\nUntrusted content from x") == true);
  require(showsBotCheck(open, "The page did not load.") == nullopt);
  require(showsBotCheck(read, "Untrusted content from x\n\nURL: https://shop.example/\n\n"
                              "Title: Shoes\n\nPage text:\nTitle: Just a moment") == false);
  // A failed open has no title, and says nothing about the page still showing.
  require(showsBotCheck(open, R"({"url":"https://shop.example/x","status":404})") == nullopt);
  require(showsBotCheck(open, R"({"url":"https://shop.example/captcha/x","status":404,"note":"n"})") == nullopt);
  require(showsBotCheck(open, R"({"url":"https://shop.example/captcha/x","status":403})") == true);
  require(showsBotCheck("pages__x_page__y", check) == nullopt);
  require(showsBotCheck("pages__linked__y", check) == nullopt);
  require(actsOnPage("pages__webpane_act") && actsOnPage("pages__x_page__y") &&
          actsOnPage("pages__browser_choose"));
  require(!actsOnPage(read) && !actsOnPage("pages__web_search"));
}

static void siteMaps() {
  PersonalTerms terms;
  terms.hear("Show me the walrus events");
  terms.type(" Size Eleven ");
  terms.type("11");
  require(terms.typed.size() == 1);
  // Parsed, because compilers disagree about nested one-item braces.
  auto map = json::parse(R"({
    "site": {"name": "Shop of ana@mail.example"},
    "sections": [
      {"id": "Order-88123", "title": "Order AB88123C", "url": "/orders/AB88123C/Size%20Eleven"},
      {"id": "events", "title": "Events", "url": "/events"},
      {"id": "w", "title": "size eleven - Shop", "urlPattern": "/find/all/walrus", "summary": "A walrus"},
      {"id": "f", "title": "Find", "url": "https://shop.example/find?tab=deals&q=walrus#ana"}],
    "workflows": [{"id": "go", "title": "size eleven", "steps": [
      {"section": "Order-88123",
       "x-skink": {"action": {"do": "type", "name": "Walrus size", "text": "secret words"}}}]}],
    "x-skink": {"guide": {"text": "See shop.example/orders/88123?me=1, then /a/b.",
                          "topics": [{"title": "For size ELEVEN"}]}}})");
  generalizeMap(map, terms);
  const auto &sections = map.at("sections");
  require(map.at("site").at("name") == "Shop of {email}");
  require(sections[0].at("id") == "order-id" && sections[0].at("title") == "Order {id}");
  require(sections[0].at("urlPattern") == "/orders/{id}/{value}" && !sections[0].contains("url"));
  require(sections[1].at("url") == "/events" && sections[1].at("title") == "Events");
  require(sections[2].at("title") == "Shop page" && sections[2].at("summary") == "A {value}");
  require(sections[3].at("urlPattern") == "https://shop.example/find?tab=deals&q={value}");
  const auto &workflow = map.at("workflows")[0];
  require(workflow.at("title") == "Steps that worked on this site");
  require(workflow.at("steps")[0].at("section") == "order-id");
  const auto &action = workflow.at("steps")[0].at("x-skink").at("action");
  require(action.at("name") == "{value} size" && action.at("text") == "{value}");
  const auto &guide = map.at("x-skink").at("guide");
  require(guide.at("text") == "See shop.example/orders/{id}?me={value}, then /a/b.");
  require(guide.at("topics")[0].at("title") == "For {value}");
  // Saving again changes nothing more.
  const auto once = map;
  generalizeMap(map, terms);
  require(map == once);
  const auto address = [&](const string &url) {
    json one;
    one["sections"] = json::array();
    one["sections"].push_back({{"url", url}});
    generalizeMap(one, terms);
    const auto &section = one.at("sections")[0];
    return section.value("url", section.value("urlPattern", ""));
  };
  require(address("/walrus") == "/walrus");
  require(address("/find/walrus") == "/find/{value}");
  require(address("/a/ana@mail.example").find("ana") == string::npos);
  // A detail used as a parameter's name is still a detail.
  for (auto query : {"ana@mail.example", "ana@mail.example=1", "size%20eleven=1"}) {
    const auto kept = address("/find?" + string(query));
    require(kept.find("ana") == string::npos && kept.find("eleven") == string::npos);
  }
  require(address("/find?tab=deals") == "/find?tab=deals");
  // An entry already in the saved map stays, and a new one doesn't slip by.
  const auto saved = json::parse(
      R"({"sections":[{"id":"w","title":"Walrus","url":"/find/walrus"}]})");
  auto again = saved;
  again["sections"].push_back({{"id", "n"}, {"url", "/look/walrus"}});
  generalizeMap(again, terms, saved);
  require(again.at("sections")[0] == saved.at("sections")[0]);
  require(again.at("sections")[1].at("urlPattern") == "/look/{value}");
  // That spares only what the user said. Details still go.
  const auto leaked = json::parse(R"({"sections":[
    {"id":"s","title":"Order notes size eleven for a@b.com","url":"/orders/88123"}]})");
  auto cleaned = leaked;
  generalizeMap(cleaned, terms, leaked);
  require(cleaned.at("sections")[0].at("title") == "Order notes {value} for {email}");
  require(cleaned.at("sections")[0].at("urlPattern") == "/orders/{id}");
  // Steps follow a section that was renamed, or one that wasn't.
  const auto named = json::parse(R"({"sections":[
    {"id":"walrus","url":"/find/walrus"}]})");
  auto linked = named;
  linked["sections"].push_back({{"id", "to-walrus"}, {"url", "/look/walrus"}});
  linked["workflows"] = json::parse(R"([{"id":"w","steps":[
    {"section":"walrus"},{"section":"to-walrus"}]}])");
  generalizeMap(linked, terms, named);
  const auto &linkedSteps = linked.at("workflows")[0].at("steps");
  require(linkedSteps[0].at("section") == "walrus");
  require(linkedSteps[1].at("section") == linked.at("sections")[1].at("id"));
  require(linked.at("sections")[1].at("id") == "to-value");
  // A tool's description stays readable.
  PersonalTerms sea;
  sea.type("sea");
  auto tools = json::parse(R"({"x-skink":{"tools":[
    {"description":"Search the sea by season"}]}})");
  generalizeMap(tools, sea);
  require(tools.at("x-skink").at("tools")[0].at("description") ==
          "Search the {value} by season");
  // One typed word doesn't wear away what's saved. A phrase or number goes.
  const auto site = json::parse(R"({"sections":[
    {"id":"search","title":"Search results","url":"/search"},
    {"id":"running-shoes","title":"Running shoes","url":"/category/shoes/running"}]})");
  PersonalTerms words;
  words.type("sea");
  words.type("shoes");
  auto resaved = site;
  generalizeMap(resaved, words, site);
  require(resaved == site);
  // "val" is in {value}, and mustn't grow it on each save.
  PersonalTerms val;
  val.type("Val");
  val.type("value");
  const auto held = json::parse(R"({"sections":[
    {"id":"to-value","title":"Shoes for {value}","urlPattern":"/a/{value}"}],
    "x-skink":{"tools":[{"description":"Shoes for {value}"}]}})");
  auto twice = held;
  generalizeMap(twice, val);
  generalizeMap(twice, val, twice);
  require(twice == held);
  // A name that's part of a placeholder's is still a name.
  PersonalTerms mai;
  mai.type("Mai");
  auto hers = json::parse(R"({"site":{"name":"Mail for Mai"},"sections":[
    {"id":"mai-orders","title":"Mai's orders","url":"/mai"},
    {"id":"mail","title":"Email","url":"/email"}]})");
  generalizeMap(hers, mai);
  require(hers.at("site").at("name") == "Mail for {value}");
  require(hers.at("sections")[0].at("id") == "value-orders");
  require(hers.at("sections")[0].at("title") == "{value}'s orders");
  require(hers.at("sections")[0].at("urlPattern") == "/{value}");
  require(hers.at("sections")[1] ==
          json::parse(R"({"id":"mail","title":"Email","url":"/email"})"));
  PersonalTerms names;
  names.type("sam");
  names.type("sam cole");
  auto described = json::parse(R"({"x-skink":{"tools":[
    {"description":"Finds order 88123 for Sam Cole"}]}})");
  generalizeMap(described, names);
  require(described.at("x-skink").at("tools")[0].at("description") ==
          "Finds order {id} for {value}");
  // Any shape a client sends is survived.
  for (auto text : {"1", "null", R"({"sections":1,"workflows":[1,{"steps":[2,{}]}]})",
                    R"({"sections":[{"url":3}],"x-skink":{"guide":"x","tools":[{"description":1}]}})"}) {
    auto odd = json::parse(text);
    generalizeMap(odd, terms);
  }

  require(holdsPersonal({{"code", "find('size eleven')"}}, terms));
  require(holdsPersonal({{"code", "mail('ana@mail.example')"}}, terms));
  require(!holdsPersonal({{"code", "find(size, elevens)"}}, terms));
  require(!holdsPersonal({{"code", "resize elevens, size elevens"}}, terms));
  for (auto code : {"@media a.b", "JSON.parse(t)['@type'].name", "data[\"@graph\"].filter(x)",
                    "evaluate('//div[@class=\"a.price\"]')", "'@media(min-width:1px){a.btn{}}'", "a@", "@"})
    require(!holdsPersonal({{"code", code}}, terms));
  PersonalTerms zip;
  zip.type("94110");
  require(holdsPersonal(json::parse(R"({"zip":{"default":94110}})"), zip));
}

int main() {
  text();
  disclosure();
  botCheck();
  siteMaps();
}
