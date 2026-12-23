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
  require(writesCommand("  pages__webpane_read  "));
  // The original case this function was written for still holds.
  require(writesCommand("pages__webpane_open(url='https://example.org')"));
  // Ordinary prose that merely mentions a tool's name is not a command.
  require(!writesCommand("The tool I used was pages__webpane_read."));
  require(!writesCommand("Thoreau says time is a stream."));
  require(!writesCommand("pages__ is a namespace prefix, not a tool name."));
}
