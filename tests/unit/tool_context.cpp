#include "tools/tool_context.h"
#include "agent/check.h"

int main() {
  using json = nlohmann::json;
  struct Call {
    std::string name, arguments;
  };
  const Call zoom{"pages__browser_control", R"({"action":"zoom_in"})"};
  require(matchesControl(std::vector<Call>{zoom}, "zoom_in"));
  require(!matchesControl(std::vector<Call>{zoom}, "zoom_out"));
  require(!matchesControl(std::vector<Call>{zoom, zoom}, "zoom_in"));
  require(!matchesControl(
      std::vector<Call>{{"pages__webpane_open", zoom.arguments}}, "zoom_in"));
  require(
      !matchesControl(std::vector<Call>{{zoom.name, "invalid"}}, "zoom_in"));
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
  struct Message {
    std::string role, content;
  };
  std::vector<Message> messages{{"user", "question"},
                                {"tool", "old"},
                                {"assistant", "call"},
                                {"tool", std::string(12288, 'x')},
                                {"tool", std::string(12288, 'y')}};
  compactResults(messages);
  require(messages[0].content == "question");
  require(messages[1].content == "[Earlier tool result omitted]");
  require(messages[2].content == "call");
  require(messages[3].content.size() == 12288 &&
          messages[4].content.size() == 12288);
  ReaderOutcome reader;
  reader.observe("pages__linked__open_reader", false,
                 "Remote reader result only. The visible page did not move.");
  require(reader.remoteOnly);
  reader.observe("pages__webpane_point", false, "Highlighted");
  reader.observe("pages__webpane_open", true, "Failed");
  require(reader.remoteOnly);
  reader.observe("pages__webpane_open", false, "Opened");
  require(!reader.remoteOnly);
}
