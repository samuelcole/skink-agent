#pragma once
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

// Clicking, typing, pressing keys and choosing in lists on a page: what a model
// may ask for, and when the person is asked first. The model's words never
// decide that alone.
// The window says what each element is, from the live page.

// How far Skink may go on a site. The numbers are the ones saved in
// grants.json. A model uses levelName(), and people read levelWords().
enum class ActingLevel { Guide = 1, WithOk = 3, OnOwn = 4 };
const char *levelName(ActingLevel level);
std::string levelWords(ActingLevel level);
std::optional<ActingLevel> levelFromName(const nlohmann::json &name);

struct PageStep {
  std::string ref, act, text, key, why, effect;
  // The entry to choose in a list, as the model named it, and as the page does.
  std::string option, entry;
  // The entry's own optgroup, by the page's words for it. Empty with none.
  std::string group;
  // What the model thinks doing it will do. Shown only when it isn't sure.
  std::string guess;
  // From the window, never the model. Empty until describeSteps().
  std::string role, name, under, pressPage, pressContext;
  // Whether role came from a real <select>, never from a page's own role on
  // something else: a div with role="listbox" reads that role too, but isn't
  // one and can't be chosen in by name.
  bool select = false;
  std::vector<std::string> alwaysAsks;
  // A small model couldn't say it has to do with what they asked for.
  bool doubted = false;
  // Display only: this task already clicked this button.
  bool repeat = false;
  // The boxes beside a button that have nothing in them, by name.
  std::vector<std::string> empty;
  std::string around; // the words on the page beside it
  // How many things to press have its name, which it is, and the words in its row if several.
  int alike = 1, nth = 1;
  // What a field without a name has in it, for the person's question only.
  std::string holds;
  std::string near;
  nlohmann::json target; // the window's whole answer, to be sent back as it was

  // What the page is sent: nothing that's only for the person.
  nlohmann::json request() const;
  // entries: with the name of an entry to choose. Never for later messages.
  std::string words(bool entries = true) const;
};

// Returns what's wrong with the model's arguments, or nothing.
std::string parseSteps(const nlohmann::json &args, std::vector<PageStep> &steps);

struct LivePage {
  std::string origin, document, pressPage;
};

struct ButtonPress {
  std::string origin, page, name, under, context;
  int alike;
  bool operator==(const ButtonPress &) const = default;
};
// No identity from a ref, an ordinal alone, or text clipped for display.
std::optional<ButtonPress> buttonPress(const LivePage &page, const PageStep &step);
// A button or other control the person said no to. Looser than ButtonPress: a
// wrong match only leaves out a question, which they can ask for, and never
// presses anything.
struct DeniedPress {
  std::string origin, page, document, role, name, under, near, around, context;
  bool same(const DeniedPress &other) const;
};
// Nothing if the step presses nothing, or if it can't be told from the others
// with its name.
std::optional<DeniedPress> deniedPress(const LivePage &page, const PageStep &step);
// The window's answer to webpane_targets, or nothing if it doesn't name a page.
std::optional<LivePage> livePage(const nlohmann::json &result);
// Adds what the window says each element is and why it always asks. Returns
// what's wrong, or nothing.
std::string describeSteps(const nlohmann::json &result,
                          std::vector<PageStep> &steps);
// Whether what a model says a step does needs the person's own yes. Only a
// plain "none" doesn't.
bool effectAsks(const std::string &effect);
bool alwaysAsks(const PageStep &step);
// Skink never types into a password or card field, whatever the person allows.
// That's for now: signing in and paying as someone isn't designed yet. This is
// the only place that decides it.
bool neverTypes(const PageStep &step);
// An entry's name too long for the question to show in full, which is left to
// the person rather than cut. The same limit typed text already has.
bool tooLongEntry(const PageStep &step);

// What the person is asked. The page's words, the agent's and the browser's
// are kept apart, so the window can say whose each is.
nlohmann::json question(const LivePage &page,
                        const std::vector<PageStep> &steps);

// At most this many bytes, never cutting a character in half.
std::string shorten(std::string text, size_t most);

// Why the window didn't take a step, in words for the model.
std::string skipped(const std::string &reason);

// What became of a step, as the chat shows it: never what was typed.
enum class StepEnd {
  Doing,
  Done,
  Not,     // the page didn't take it
  Unknown, // no clear answer, so it may have happened
  Left     // the person said no, or has the page
};
std::string stepLine(const PageStep &step, StepEnd end);
// A step that Skink knows wasn't done: "The page changed, so Skink didn't press
// “Next”." or, for another reason, "Skink couldn't press “Next”. …"
std::string didNot(const PageStep &step, bool pageChanged);
// Keep the cleaned name before display shortening for matching retries.
// Never keep the text to type or a page ref. Generic labels have no name.
struct SkippedControl {
  std::string name, label, action;
};
using SkippedSteps = std::vector<SkippedControl>;
SkippedSteps skippedSteps(const std::vector<PageStep> &steps, size_t from);
std::string didNotTry(const SkippedSteps &original, const SkippedSteps &deferred);
// "… so “Password” is yours to fill in."
std::string yoursToFill(const std::vector<std::string> &names);
std::string quotedName(const PageStep &step);
// "Not done yet: “Send”." for the end of an answer that stopped before these.
std::string notDoneYet(const SkippedSteps &steps, size_t most = 3);
// One line for the rest of a list the person has just read: `left` steps from
// this one on, after `ran` of them.
std::string leftLine(const PageStep &step, size_t left, bool ran);
// Not for a reason the window doesn't explain: then nobody knows.
StepEnd endFor(const std::string &reason);
