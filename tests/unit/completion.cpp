#include "agent/check.h"
#include "providers/completion.h"

static std::string reply(const std::string &content,
                         const std::string &tool = "pages__webpane_open") {
  common_chat_msg msg;
  msg.role = "tool";
  msg.tool_name = tool;
  msg.content = content;
  return noToolSummaryReply(msg);
}

static std::string opened(const std::string &url) {
  return reply(R"({"url":")" + url + R"(","title":"t"})");
}

int main() {
  const std::string generic = "The tool returned without a summary.";

  require(opened("https://en.wikipedia.org/wiki/Main_Page") ==
          "Opened en.wikipedia.org.");
  require(opened("https://en.wikipedia.org/wiki/Mercury_(planet)") ==
          "Opened en.wikipedia.org.");
  require(opened("https://example.com") == "Opened example.com.");
  require(opened("https://example.com?q=1") == "Opened example.com.");
  require(opened("http://127.0.0.1:8080/a.html") == "Opened 127.0.0.1:8080.");
  require(reply(R"({"url":"https://example.com/","title":"","status":200})") ==
          "Opened example.com.");

  require(reply(R"({"url":"https://example.com/","title":"t"})",
                "pages__webpane_read") == generic);

  // Not shown to the user, then shown with an HTTP error.
  require(reply(R"({"url":"https://example.com/x","status":404})") == generic);
  require(reply(R"({"url":"https://example.com/x","title":"t","status":410})") ==
          generic);

  // Nothing a redirect puts in the url reaches the chat except the real host.
  require(opened("https://a.example/x)[SignIn](https://evil.example/login)") ==
          "Opened a.example.");
  require(opened("https://bank.example@evil.example/") ==
          "Opened evil.example.");
  require(opened("https://[x](https://evil.example)/") == generic);
  require(opened("https://a.example\\u0001/") == generic);

  for (const char *bad :
       {"", "not json", "[]", "null", R"({"title":"t"})",
        R"({"url":"","title":"t"})", R"({"url":null,"title":"t"})",
        R"({"url":42,"title":"t"})", R"({"url":"https://","title":"t"})",
        R"({"url":"about:blank","title":"t"})"})
    require(reply(bad) == generic);
}
