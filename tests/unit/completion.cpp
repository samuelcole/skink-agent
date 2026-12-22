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
}
