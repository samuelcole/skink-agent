#include "agent/check.h"
#include "providers/completion.h"

int main() {
  // A successful pages__webpane_open names the url plainly.
  common_chat_msg open;
  open.role = "tool";
  open.tool_name = "pages__webpane_open";
  open.content = R"({"url":"https://en.wikipedia.org/","title":"Wikipedia"})";
  require(noToolSummaryReply(open) == "Opened https://en.wikipedia.org/.");

  // Any other tool keeps the original generic line, whatever its content.
  common_chat_msg read = open;
  read.tool_name = "pages__webpane_read";
  require(noToolSummaryReply(read) ==
          "The tool returned without a summary.");

  // A webpane_open result that isn't the expected JSON object, that has no
  // url, an empty url, or a non-string url, all fall back to the generic
  // line rather than throwing or naming an empty destination. None of these
  // should occur in practice (see pages.cpp/SkinkUIParent.sys.mjs), but the
  // fallback must never let an unexpected shape fail the whole turn.
  for (const std::string &bad : {
           "not json",
           "[]",
           R"({"title":"no url field"})",
           R"({"url":""})",
           R"({"url":null})",
           R"({"url":42})",
       }) {
    common_chat_msg malformed = open;
    malformed.content = bad;
    require(noToolSummaryReply(malformed) ==
            "The tool returned without a summary.");
  }

  // A page the user never saw (webPane.ts's page.shown===false branch,
  // which omits "title" entirely) never claims success, however plain its
  // url.
  common_chat_msg unshown = open;
  unshown.content =
      R"({"url":"https://en.wikipedia.org/missing","status":404,"note":"..."})";
  require(noToolSummaryReply(unshown) ==
          "The tool returned without a summary.");

  // A page the site answered with an HTTP error, even though the user did
  // see it (title present), isn't named a success either.
  common_chat_msg errorStatus = open;
  errorStatus.content =
      R"({"url":"https://en.wikipedia.org/gone","title":"Gone","status":410})";
  require(noToolSummaryReply(errorStatus) ==
          "The tool returned without a summary.");

  // A non-error status, or none at all, still succeeds.
  common_chat_msg okStatus = open;
  okStatus.content =
      R"({"url":"https://en.wikipedia.org/","title":"Wikipedia","status":200})";
  require(noToolSummaryReply(okStatus) == "Opened https://en.wikipedia.org/.");

  // An empty title still counts as shown: the field just needs to exist.
  common_chat_msg blankTitle = open;
  blankTitle.content = R"({"url":"https://en.wikipedia.org/","title":""})";
  require(noToolSummaryReply(blankTitle) ==
          "Opened https://en.wikipedia.org/.");

  // A url that could inject markdown or carry a control character, however
  // it got there (a site's own redirect chooses this value), is never
  // echoed verbatim: it falls back rather than being escaped.
  for (const std::string &url : {
           "https://a.example/x)[SignIn](https://evil.example/login)",
           "https://a.example/`rm -rf`",
           "https://a.example/<script>",
           "https://a.example/*bold*",
           "https://a.example/a b",
       }) {
    common_chat_msg unsafe = open;
    unsafe.content = R"({"url":")" + url + R"(","title":"t"})";
    require(noToolSummaryReply(unsafe) ==
            "The tool returned without a summary.");
  }

  // A control character, properly JSON-escaped so parsing still succeeds,
  // is caught by the same check rather than being echoed raw.
  common_chat_msg control = open;
  control.content = R"({"url":"https://a.example/\u0001","title":"t"})";
  require(noToolSummaryReply(control) ==
          "The tool returned without a summary.");
}
