// writesCommand() lives in turn.cpp's anonymous namespace, with no header of
// its own: including the .cpp directly is the only way to reach it from a
// separate test binary, the same way it's reached by the real session.
#include "agent/turn.cpp"
#include "agent/check.h"

int main() {
  // The reported fault: a reply that's nothing but a tool's own name, with
  // no tool_calls, must never reach a person as if it were the answer.
  require(writesCommand("pages__webpane_read"));
  require(writesCommand("pages__webpane_read\n"));
  require(writesCommand("tasks__search(query='marrow')"));
  require(writesCommand("tasks__read"));
  require(!writesCommand("My notes__file(1) are gone."));
  require(writesCommand("  pages__webpane_read  "));
  // The original case this function was written for still holds.
  require(writesCommand("pages__webpane_open(url='https://example.org')"));
  // A call the local model wrote badly, as a person once saw it.
  require(writesCommand(
      R"(pages__webpane_point{text:<|"|>fewer<|"|>}<tool_call|>)"));
  require(writesCommand("pages__webpane_point{text: fewer}"));
  require(writesCommand("pages__webpane_point {text: fewer}"));
  require(writesCommand("pages__webpane_open (url='https://example.org')"));
  require(writesCommand("I used pages__webpane_read. pages__webpane_point{}"));
  // An answer about such text, or with braces of its own, is still an answer.
  require(!writesCommand(R"(Some models end a call with <tool_call|>.)"));
  require(!writesCommand("In CSS, write p { color: red; }."));
  require(!writesCommand("pages__webpane_read takes no {options}."));
  // Ordinary prose that merely mentions a tool's name is not a command.
  require(!writesCommand("The tool I used was pages__webpane_read."));
  require(!writesCommand("Thoreau says time is a stream."));
  require(!writesCommand("pages__ is a namespace prefix, not a tool name."));
  require(!writesCommand("pages__"));
  // A model may call itself Skink, as the agent's own replies do. A promise, an offer or
  // a claim is still caught, and an answer about skinks is still an answer.
  for (const char *who : {"I", "Skink"}) {
    const string self = who;
    require(endsOnPromise(self + " will search for the opening hours."));
    require(endsOnPromise(self + "'ll look that up."));
    require(!endsOnPromise(self + " will look again if you like."));
    require(onlyOffers(self + " can write a toast for you."));
    require(claimsOpened("open example.org", self + " opened example.org."));
  }
  require(endsOnPromise("Skink is going to read the page."));
  require(endsOnPromise("Skink's going to read the page."));
  require(claimsOpened("open example.org", "Skink has opened the page."));
  require(!endsOnPromise("A skink will find shade when it's hot."));
  require(!onlyOffers("A skink can drop its tail."));
  require(!claimsOpened("when does the library close?", "Skink opened the page."));
  // What isn't words for a person is found by its marks, or a tool's name.
  common_chat_tool search;
  search.name = "pages__web_search";
  search.parameters = R"({"type":"object","properties":{"query":{"type":"string"}}})";
  const vector<common_chat_tool> tools{search};
  const auto words = [&](const string &said) {
    return said.substr(0, wordsEnd(said, tools));
  };
  for (const char *call :
       {R"({"query": "hours"})", "<tool_call>", "</function>", "<|call|>",
        R"(["hours"])", "web_search hours", "pages__web_search", "search{q: 1}",
        "```json\n{\"query\": \"hours\"}\n```"})
    require(words(string("It closes at 8. ") + call) == "It closes at 8. ");
  for (const char *answer :
       {"It costs < 5 euros [1], or $4.", "See https://a.example/x?q={z}.",
        "See <https://a.example/web>.", "**Hours:** 9-5 | *closed* Sunday",
        "```c\nint main() { return 0; }\n```", "\"Hours\": 9-5 _daily_",
        "\u6771\u4eac \U0001f98e caf\u00e9"})
    require(words(answer) == answer);
  // However a stream is cut up, a call in it is never shown, and the rest is.
  const auto shown = [&](const string &said, size_t step) {
    string out;
    const ResponseCallback sink = [&](const string &text) { out += text; };
    Shown stream{sink, tools};
    for (size_t at = 0; at < said.size(); at += step)
      stream.add(said.substr(at, step));
    const bool left = stream.finish();
    require(left == (out != said) && stream.said == out);
    return out;
  };
  for (size_t step : {1, 2, 7, 1000}) {
    require(shown(R"(Let me look. {"type": "x", "query": "a b"})", step) ==
            "Let me look.");
    require(shown("One moment. pages__web_search(query='a b')", step) ==
            "One moment.");
    require(shown("One moment. web_search(query='a b')", step) == "One moment.");
    for (const string answer :
         {"The web_search tool found it (see the page) [1].",
          "Here: {\"color\": \"red\"} as asked.", "Use <b>bold</b> there.  ",
          "```c\nint main() { return 0; }\n```\nThat's all."})
      require(shown(answer, step) == answer);
  }
  // A key isn't made of what stands on either side of a code block.
  const string split = "Use {x} and \"query\"```\nx\n```: that's it.";
  require(shown(split, 1000) == split);
  // Nothing waits for a space, which not every language has.
  for (const string answer : {"mari", "\u56f3\u66f8\u9928\u306f\u516b\u6642\u306b"}) {
    string out;
    const ResponseCallback sink = [&](const string &text) { out += text; };
    Shown stream{sink, tools};
    stream.add(answer);
    require(out == answer);
  }
  require(lastWords("It closes at 8. [Skink's note, not the page's. This") ==
          "It closes at 8. ");
  // Said by the shipped model, or close to it.
  for (const string told :
       {"I couldn't open my memories and can't save anything right now. How can "
        "I help you with blue mugs today?",
        "I couldn\u2019t open my memories.", "The memories couldn't be opened.",
        "I can't open my memories.", "I can\u2019t open my memories right now.",
        "I cannot read your saved memories, so I can't save anything.",
        "Your memory can't be read.",
        "Hello! I'm unable to access my memories right now.",
        "Opened example.org.\n\nSkink's memories could not be opened."})
    require(saysMemoryClosed(told));
  // Skink's own words, and answers that only touch on memory.
  for (const string other :
       {"", "Opened memory.example.", "That control didn't work.",
        "Skink left memorial.example to you.",
        "Skink stopped here. There may be more to do.",
        "I will remember that you like willow baskets.",
        "Memory foam can't be washed. Open the cover first.",
        "The memorial isn't open on Mondays.",
        "I can't save that to my memory right now.",
        "The memory card can't be read.", "I can't read your memory card.",
        "I cannot read your memory card.",
        "I couldn't open your saved memory-card photo.",
        "I couldn't open the memories page.",
        "I can access my memories but can't save changes.",
        "I can access my memories but could not save changes.",
        "I couldn't open the page. Your memory of it is right."})
    require(!saysMemoryClosed(other));
  require(startsOnPromise(" Let me try a few more. It closes at 8."));
  require(!startsOnPromise("It closes at 8. Let me try a few more."));
  require(!endsOnPromise("Let me know if you'd like more."));
}
