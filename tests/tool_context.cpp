#include "../tool_context.h"
#include <cassert>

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
  assert(index.size() < 12288);
  assert(index.find("Chapter 2 \"Title\" \"chapter-1-1-2\"") != std::string::npos);
  assert(index.find("Chapter 300 ") != std::string::npos);
  assert(toolContext(name, "not JSON") == "not JSON");
  assert(toolContext("read", "short") == "short");
  auto clipped = toolContext("read", std::string(12287, 'x') + "📚");
  assert(clipped.at(12287) == '\n');
  assert(clipped.ends_with("[remaining tool output omitted]"));
}
