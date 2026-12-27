// The cases of goose's siteTools tests that don't need a page.
#include "learning/site_tools.h"
#include <cstdio>
#include <cstdlib>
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

int main() {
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

  // Nothing about the person, in any part, and the reason never repeats it.
  PersonalTerms terms;
  terms.type("Quillfeather");
  for (const json &bad : {json{{"code", "return find('Quillfeather')"}}, json{{"description", "Finds quillfeather."}},
                          json{{"code", "return 'ana@example.org'"}}, json{{"name", "quillfeather"}},
                          json{{"inputSchema", {{"type", "object"}, {"title", "Quillfeather"}}}},
                          json{{"inputSchema", {{"type", "object"}, {"properties", {{"Quillfeather", json::object()}}}}}}}) {
    require(parsed(bad, why, terms).is_null() && !why.empty());
    require(!has(why, "uillfeather") && !has(why, "ana@"));
  }
  require(!parsed(json::object(), why, terms).is_null());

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
