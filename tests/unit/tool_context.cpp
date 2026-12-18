#include "tools/tool_context.h"
#include "agent/check.h"

int main() {
  using json = nlohmann::json;
  const auto name = "pages__reader_page__outline_tale";
  json sections = json::array({{{"id", "book-1"}}, {{"id", "part-1-1"}}});
  for (int i = 1; i <= 300; ++i)
    sections.push_back({{"id", "chapter-1-1-" + std::to_string(i)},
                        {"title", "Title"},
                        {"url", std::string(240, 'x')}});
  auto outline = json{{"sections", sections}}.dump();
  auto index = toolContext(name, outline);
  require(index.size() < 12288);
  require(index.find("Chapter 2 \"Title\" \"chapter-1-1-2\"") !=
          std::string::npos);
  require(index.find("Chapter 300 ") != std::string::npos);
  require(toolContext(name, "not JSON") == "not JSON");
  require(toolContext("read", "short") == "short");
  auto clipped = toolContext("read", std::string(12287, 'x') + "📚");
  require(clipped.at(12287) == '\n');
  require(clipped.ends_with("[remaining tool output omitted]"));
}
