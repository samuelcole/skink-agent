// The cases of goose's siteTools tests that don't need a page.
#include "learning/site_guides.h"
#include "learning/site_tools.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
using namespace std;
using json = nlohmann::json;
#define require(...) \
  ((__VA_ARGS__) ? void() : (fprintf(stderr, "line %d: %s\n", __LINE__, #__VA_ARGS__), exit(1)))

static bool has(const string &text, const string &part) { return text.find(part) != string::npos; }

static const json good = {
    {"name", "find_orders"},
    {"description", "Looks up your recent\n orders."},
    {"inputSchema",
     {{"type", "object"},
      {"properties", {{"year", {{"type", "number"}}}, {"page", {{"type", "number"}}}}},
      {"required", {"year"}}}},
    {"code", "const r = await fetch('/api/orders?year=' + input.year); return r.json();"}};

static json parsed(json change, string &problem, const PersonalTerms &terms = {}) {
  auto tool = good;
  tool.update(change);
  return parseSiteTool(tool, terms, problem);
}

static void kept() {
  const auto root = filesystem::temp_directory_path() / ("skink-tools-" + to_string(random_device{}()));
  SiteGuides guides;
  bool memory = true;
  guides.open(root.string(), [&] { return memory; });
  const string shop = "https://shop.example";
  const auto yes = [](const string &) { return true; };
  PersonalTerms terms;
  terms.hear("Where are the orders for Marlowe at the shop?");

  // A word in the question alone no longer rules a tool out.
  auto tool = good;
  for (const auto &[key, value] : multimap<string, string>{{"code", "return find('marlowe')"}, {"code", "return {marlowe: 1}"},
                                                       {"name", "find_marlowe"}, {"description", "For Marlowe."}}) {
    auto bad = good;
    bad["name"] = "find_past";
    bad["description"] = "Looks up a past year.";
    bad["code"] = "return input.year";
    bad[key] = value;
    require(guides.checkTool(shop, bad, terms).problem.empty());
  }
  // The site's own name isn't theirs.
  tool["name"] = "shop_year";
  tool["description"] = "Looks up a past year.";
  tool["code"] = "return fetch('/shop/' + input.year)";
  // A draft may have passed before this text was recalled. Check again at commit.
  require(guides.checkTool(shop, tool, terms).problem.empty());
  require(!guides.keepTool(shop, tool, terms, yes, {}, {"Looks up a past year."}).empty());
  require(guides.tools(shop).empty());
  require(guides.keepTool(shop, tool, terms, yes).empty());
  auto saved = guides.tools(shop);
  require(saved.size() == 1 && saved[0].at("name") == "shop_year" && !saved[0].at("revision").get<string>().empty());
  require(guides.list("").at("total") == 1);

  // Runs count for the tool that ran, not for one mended meanwhile.
  const string first = saved[0].at("revision");
  guides.toolRan(shop, "shop_year", first, false);
  require(guides.tools(shop)[0].at("failures") == 1);
  tool["code"] = "return input.year";
  require(guides.keepTool(shop, tool, terms, yes).empty());
  saved = guides.tools(shop);
  require(saved.size() == 1 && saved[0].at("revision") != first && !saved[0].contains("failures"));
  guides.toolRan(shop, "shop_year", first, false);
  require(!guides.tools(shop)[0].contains("failures"));

  // Not with memory off, not after Stop, and not on a home network's site.
  tool["name"] = "other";
  memory = false;
  require(!guides.keepTool(shop, tool, terms, yes).empty());
  memory = true;
  require(!guides.keepTool(shop, tool, terms, [](const string &) { return false; }).empty());
  require(!guides.keepTool("https://nas.local", tool, terms, yes).empty());
  require(guides.tools(shop).size() == 1);

  // A changed file is checked like an AI's answer.
  const auto path = root / "site-guides" / "https-shop.example.tools";
  require(filesystem::exists(path));
  json file = json::parse(ifstream(path));
  file["tools"][0]["name"] = "Not A Name";
  ofstream(path) << file.dump();
  require(guides.tools(shop).empty());
  ofstream(path) << "{";
  require(guides.tools(shop).empty() && guides.keepTool(shop, tool, terms, yes).empty());

  // Forgotten with the site, and what was being written then isn't kept.
  const auto started = guides.generation();
  guides.forget(shop);
  require(guides.tools(shop).empty() && !filesystem::exists(path));
  require(!guides.keepTool(shop, tool, terms, yes, started).empty() && guides.tools(shop).empty());
  // A task that began before anything was ever forgotten, so with no marker.
  {
    const auto fresh = root / "fresh";
    SiteGuides first;
    first.open(fresh.string());
    const auto none = first.generation();
    require(none.empty());
    first.clear();
    require(!first.keepTool(shop, tool, terms, yes, none).empty() && first.tools(shop).empty());
  }
  // The same when everything is cleared at once.
  const auto before = guides.generation();
  require(guides.keepTool(shop, tool, terms, yes, before).empty() && guides.tools(shop).size() == 1);
  guides.clear();
  require(guides.tools(shop).empty() && !filesystem::exists(path));
  require(!guides.keepTool(shop, tool, terms, yes, before).empty() && guides.tools(shop).empty());
  filesystem::remove_all(root);
}

// Unlike a topic, a tool only checks whole field values. Changing the spelling,
// splitting digits into boxes or just saying the number is not caught.
static void wholeValues() {
  const auto root = filesystem::temp_directory_path() / ("skink-numbers-" + to_string(random_device{}()));
  SiteGuides guides;
  guides.open(root.string());
  const string shop = "https://shop1800.example";
  const auto why = [&](const PersonalTerms &terms, const string &code) {
    auto tool = good;
    tool["code"] = code;
    return guides.checkTool(shop, tool, terms).problem;
  };
  const auto refused = [&](const char *, const string &wrote, const string &code) {
    PersonalTerms typed, said;
    typed.type(wrote);
    said.hear("Use " + wrote + " please");
    require(!why(typed, "return '" + wrote + "'").empty());
    require(why(typed, code).empty());
    require(why(said, "return '" + wrote + "'").empty());
  };
  refused("card", "4111 1111 1111 1111", "return pay('4111111111111111')");
  refused("card", "4111111111111111", "return pay('4111 1111 1111 1111')");
  refused("card", "4111111111111111", "return pay('4111-1111-1111-1111')");
  refused("card", "4111-1111-1111-1111", "return pay(4111_1111_1111_1111)");
  refused("card", "4111 1111 1111 1111", "return pay(['4111','1111','1111','1111'])");
  refused("card", "4111 1111 1111 1111", "return fetch('/pay?card=4111%201111%201111%201111')");
  refused("card and expiry", "4111 1111 1111 1111 12/27", "return pay('4111111111111111', 5)");
  refused("code", "482 913", "return enter('482913')");
  refused("code", "482913", "return enter('482-913')");
  refused("phone", "+1 (415) 555-0132", "return call('4155550132')");
  refused("phone", "415.555.0132", "return call('+14155550132')");
  refused("date", "1984-03-07", "return born('19840307')");
  refused("date", "19840307", "return born('1984/03/07')");
  refused("short code", "4829", "return enter('48-29')");
  refused("short code", "48 29", "return enter(4829)");
  // In the inputs too, as a number.
  {
    PersonalTerms terms;
    terms.type("482 913");
    auto tool = good;
    tool["inputSchema"]["properties"]["year"]["default"] = 482913;
    require(guides.checkTool(shop, tool, terms).problem.empty());
    terms.type("482913");
    require(!guides.checkTool(shop, tool, terms).problem.empty());
  }
  // A card or a code typed one box at a time, even with the same digits twice.
  for (const auto &[boxes, code] : vector<pair<vector<string>, string>>{
           {{"4929", "1183", "7264", "5031"}, "return pay('4929118372645031')"},
           {{"Ana", "4111", "1111", "1111", "1111", "12/27"}, "return pay('4111 1111 1111 1111')"},
           {{"4", "8", "2", "9", "1", "3"}, "return enter('482913')"}}) {
    PersonalTerms terms;
    for (const auto &box : boxes)
      terms.type(box);
    // The second example still has a whole 4111 field in it.
    require(why(terms, code).empty() == (boxes.front() != "Ana"));
  }
  refused("code after letters", "PIN482913", "return enter('482-913')");
  refused("code between letters", "AB482913C", "return enter('482913')");
  // A word without its accent.
  for (const auto &[wrote, code] : multimap<string, string>{
           {"José", "return find('jose')"}}) {
    PersonalTerms terms;
    terms.type(wrote);
    require(why(terms, code).empty());
  }
  // Words that are in most code say nothing about anyone.
  for (const char *wrote : {"2 tickets in Paris", "What if I go", "ID", "2", "for this"}) {
    PersonalTerms terms;
    terms.type(wrote);
    require(why(terms, "for (const i in rows) if (i > 2) return new Map([[this.id, i]])").empty());
  }
  // Other numbers are how a site works, and the site's own name is no secret.
  PersonalTerms terms;
  terms.type("4111 1111 1111 1111");
  terms.hear("Ask shop1800 for 2 tickets on 3 May 2026, 482 913 is my code");
  for (const char *code : {"await wait(5000); return fetch('/api/v2/orders?limit=2500')",
                           "return fetch('https://shop1800.example/orders')",
                           "const id = 20260101; return rows.slice(0, 10)"})
    require(why(terms, code).empty());
  filesystem::remove_all(root);
}

int main() {
  kept();
  wholeValues();
  string why;
  const auto tool = parsed(json::object(), why);
  require(why.empty() && tool.at("description") == "Looks up your recent orders.");
  require(tool.at("destructive") == false && tool.at("readsOnly") == false && tool.at("source") == "learned");

  // Out of shape, or too long. An unknown field is dropped, not kept.
  for (const json &bad : {json{{"name", "Find-Orders"}}, json{{"name", string(49, 'a')}}, json{{"name", 3}},
                          json{{"description", " \n "}}, json{{"description", string(601, 'a')}},
                          json{{"code", " "}}, json{{"code", string(8001, 'a')}},
                          json{{"inputSchema", {{"type", "string"}}}}, json{{"inputSchema", "object"}},
                          json{{"inputSchema", {{"type", "object"}, {"title", string(4000, 'a')}}}},
                          json{{"readsOnly", true}, {"destructive", true}}})
    require(parsed(bad, why).is_null() && !why.empty());
  require(parseSiteTool("a tool", {}, why).is_null() && !why.empty());
  require(!parsed({{"secret", "x"}, {"source", "publisher"}}, why).contains("secret"));
  require(parsed({{"source", "publisher"}}, why).at("source") == "learned");

  // Check the name too, and schema keys and values before JSON escaping.
  PersonalTerms terms;
  terms.type("Quillfeather");
  for (const json &bad : {json{{"code", "return find('Quillfeather')"}}, json{{"description", "Finds quillfeather."}},
                          json{{"code", "return 'ana@example.org'"}}, json{{"description", "Ask ana@example.org"}},
                          json{{"inputSchema", {{"type", "object"}, {"title", "Quillfeather"}}}},
                          json{{"inputSchema", {{"type", "object"}, {"properties", {{"Quillfeather", json::object()}}}}}}}) {
    require(parsed(bad, why, terms).is_null() && !why.empty());
    require(!has(why, "uillfeather") && !has(why, "ana@"));
  }
  for (const string value : {"Red \"Quill\"", "Back\\slash", "First\nSecond"}) {
    terms.type(value);
    for (const json &schema : {json{{"type", "object"}, {"default", value}},
                               json{{"type", "object"}, {"properties", {{value, json::object()}}}}}) {
      require(!parsed({{"inputSchema", schema}}, why).is_null());
      require(parsed({{"inputSchema", schema}}, why, terms).is_null());
    }
  }
  require(parsed({{"name", "quillfeather"}}, why, terms).is_null());
  terms.type("sea");
  require(!parsed({{"code", "return search(input)"}}, why, terms).is_null());
  require(parsed({{"code", "return 'SEA'"}}, why, terms).is_null());

  // Twelve a site. The thirteenth is refused, and none is dropped for it.
  json tools;
  for (int i = 0; i < 12; ++i)
    require(putSiteTool(tools, parsed({{"name", "t" + to_string(i)}}, why)));
  require(!putSiteTool(tools, parsed({{"name", "t12"}}, why)) && tools.size() == 12);
  noteToolRun(tools, "t0", false);
  noteToolRun(tools, "t0", false);
  noteToolRun(tools, "missing", false);
  require(tools[0].at("failures") == 2 && has(siteToolIndex(tools, {}), "failed its last 2 runs"));
  noteToolRun(tools, "t0", true);
  require(!tools[0].contains("failures"));
  noteToolRun(tools, "t0", false);
  require(putSiteTool(tools, parsed({{"name", "t0"}, {"description", "Newer words."}}, why)));
  require(tools.size() == 12 && tools[0].at("description") == "Newer words." && !tools[0].contains("failures"));

  // The site's own win, and one of Skink's with the same name isn't listed.
  json two = json::array({tool, parsed({{"name", "add_item"}, {"destructive", true}}, why)});
  const auto shown = siteToolIndex(two, {"add_item", "add_item", "bad\nname"});
  require(has(shown, "offers its own tools: add_item. ") && has(shown, "- find_orders(page?, year): "));
  require(!has(shown, "- add_item(") && !has(shown, "bad") && !has(shown, "fetch("));
  require(has(siteToolIndex(two, {}), "(changes things)"));
  require(siteToolIndex(json(), {}).empty() && siteToolIndex(json::array({3}), {}).empty());
  require(siteHasTool({"a"}, "a") && !siteHasTool({"a"}, "b"));
  puts("site tools ok");
}
