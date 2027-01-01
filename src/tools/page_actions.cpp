#include "page_actions.h"
#include "lookup.h"
#include <algorithm>
#include <array>
#include <regex>
#include <string_view>
using namespace std;
using json = nlohmann::json;

namespace {
constexpr size_t kMostSteps = 50, kMostTyped = 1000, kMostWhy = 300;
// An entry's name, and all the names told to a model that asked for another.
constexpr size_t kMostEntry = 500, kMostNames = 4000;
// The most an entry's name can be and still be shown in full in the question:
// the same limit typed text already has, for the same reason (longText() in
// pageAsk.ts). Longer than this is left to the person, never cut.
constexpr size_t kMostEntryShown = 80;

string stringAt(const json &object, const char *key) {
  const auto it = object.find(key);
  return it != object.end() && it->is_string() ? it->get<string>() : "";
}
// Models fill in every argument, so a blank one counts as not sent.
bool sent(const json &object, const char *key) {
  const auto it = object.find(key);
  return it != object.end() && !it->is_null() && *it != "";
}
bool blank(const string &text) {
  return text.find_first_not_of(" \t\r\n") == string::npos;
}
size_t characters(const string &text) {
  return count_if(text.begin(), text.end(),
                  [](char c) { return (c & 0xC0) != 0x80; });
}
template <size_t N>
bool oneOf(const string &value, const array<string_view, N> &values) {
  return find(values.begin(), values.end(), value) != values.end();
}
constexpr array<string_view, 10> kKeys = {
    "Enter",     "Escape",     "Tab",   "ArrowUp",   "ArrowDown",
    "ArrowLeft", "ArrowRight", "Space", "Backspace", "Delete"};
constexpr array<string_view, 6> kEffects = {"none",  "pays",    "publishes",
                                            "sends", "deletes", "unsure"};
} // namespace

string shorten(string text, size_t most) {
  if (text.size() <= most)
    return text;
  while (most > 0 && (text[most] & 0xC0) == 0x80) // mid UTF-8 sequence
    --most;
  return text.substr(0, most) + "…";
}

const char *levelName(ActingLevel level) {
  return level == ActingLevel::Guide    ? "guide"
         : level == ActingLevel::WithOk ? "act_with_ok"
                                        : "act_on_own";
}
string levelWords(ActingLevel level) {
  // What the window calls them. A model repeats what it's told.
  const string words = level == ActingLevel::Guide    ? "You drive"
                       : level == ActingLevel::WithOk ? "Ask me first"
                                                      : "Do it for me";
  return "\"" + words + "\" (" + levelName(level) + ")";
}
optional<ActingLevel> levelFromName(const json &name) {
  for (auto level :
       {ActingLevel::Guide, ActingLevel::WithOk, ActingLevel::OnOwn})
    if (name == levelName(level))
      return level;
  return nullopt;
}

// What's typed, as the question can show it: without marks that nobody sees, or
// that turn the words around them. Joiners and the marks that pick an emoji's
// look stay, since scripts and emoji need them.
static string seenOnly(const string &text) {
  static const array<pair<uint32_t, uint32_t>, 15> unseen = {{
      {0x00, 0x08}, {0x0b, 0x0c}, {0x0e, 0x1f}, {0x7f, 0x9f}, {0xad, 0xad},
      {0x34f, 0x34f}, {0x61c, 0x61c}, {0x115f, 0x1160}, {0x180b, 0x180f},
      {0x200b, 0x200b}, {0x200e, 0x200f}, {0x202a, 0x202e}, {0x2060, 0x206f},
      {0xfff0, 0xfffb}, {0xe0000, 0xe0fff}}};
  static const array<uint32_t, 3> others = {0x3164, 0xfeff, 0xffa0};
  string out;
  for (size_t i = 0; i < text.size();) {
    const unsigned char c = text[i];
    const size_t length = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    uint32_t point = c < 0x80 ? c : c & (0xff >> (length + 1));
    for (size_t k = 1; k < length && i + k < text.size(); ++k)
      point = point << 6 | (static_cast<unsigned char>(text[i + k]) & 0x3f);
    if (none_of(unseen.begin(), unseen.end(),
                [&](const auto &range) {
                  return point >= range.first && point <= range.second;
                }) &&
        ranges::find(others, point) == others.end())
      out += text.substr(i, length);
    i += length;
  }
  return out;
}

json PageStep::request() const {
  json out = {{"ref", ref}, {"do", act}};
  if (act == "type")
    out["text"] = text;
  if (act == "press")
    out["key"] = key;
  if (act == "choose")
    out["option"] = option;
  return out;
}
// How a chosen entry's own optgroup is named beside it: "from", as in the
// question (pageAsk.ts).
// Both are already quoted, by whichever rule the caller uses for the page's
// words.
static string withGroup(const string &shown, const string &group) {
  return group.empty() ? shown : shown + " from " + group;
}
string PageStep::words(bool entries) const {
  const string on = name.empty() ? role : role + " " + json(name).dump();
  return act == "click"   ? "click " + on
         : act == "press" ? "press " + key + " on " + on
         : act == "choose"
             ? "choose " +
                   (entries ? withGroup(json(entry.empty() ? option : entry).dump(),
                                        entry.empty() || group.empty() ? "" : json(group).dump())
                            : "an entry") +
                   " in " + on
                          : "type into " + on;
}

// The model's words are shown beside the app's own, so they can't start a line
// that looks like one of them.
static string oneLine(string text) {
  for (char &c : text)
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
      c = ' ';
  return text;
}

string parseSteps(const json &args, vector<PageStep> &steps) {
  const auto actions = args.find("actions");
  if (actions == args.end() || !actions->is_array() || actions->empty())
    return "Give at least one action.";
  if (actions->size() > kMostSteps)
    return "Send at most " + to_string(kMostSteps) + " actions at a time.";
  for (const auto &given : *actions) {
    const string n = "Action " + to_string(steps.size() + 1);
    if (!given.is_object())
      return n + " must be an object.";
    PageStep step;
    step.ref = stringAt(given, "ref");
    step.act = stringAt(given, "do");
    step.why = stringAt(given, "why");
    if (step.ref.empty() || step.ref.size() > 64)
      return n + " needs a ref.";
    if (step.act != "click" && step.act != "type" && step.act != "press" &&
        step.act != "choose")
      return n + ": do is click, type, press or choose.";
    if (step.act == "type") {
      if (!given.contains("text") || !given.at("text").is_string())
        return n + " needs text to type.";
      step.text = seenOnly(given.at("text"));
      if (characters(step.text) > kMostTyped)
        return n + ": type at most " + to_string(kMostTyped) +
               " characters at a time, so the user can read it all.";
    } else if (sent(given, "text")) {
      return n + ": text is only for type.";
    }
    if (step.act == "choose") {
      step.option = stringAt(given, "option");
      if (blank(step.option) || characters(step.option) > kMostTyped)
        return n + " needs option: the name of the entry to choose.";
    } else if (sent(given, "option")) {
      return n + ": option is only for choose.";
    }
    if (step.act == "press") {
      step.key = stringAt(given, "key");
      if (!oneOf(step.key, kKeys))
        return n + ": that key can't be pressed. Use Enter, Escape, Tab, "
                   "Space, Backspace, Delete or an arrow key.";
    } else if (sent(given, "key")) {
      return n + ": key is only for press. To press a key after typing, add a "
                 "press action on the same ref.";
    }
    if (blank(step.why))
      return n + " needs a short why; the user sees it.";
    step.why = shorten(oneLine(step.why), kMostWhy);
    // Anything that isn't plainly called harmless asks, no answer included.
    step.effect = stringAt(given, "effect");
    if (!oneOf(step.effect, kEffects))
      step.effect = "unsure";
    // A guess never replaces the question or softens it, so one that's missing
    // or malformed is left out.
    if (const string guess = stringAt(given, "happens");
        step.effect == "unsure" && !blank(guess))
      step.guess = shorten(oneLine(guess), kMostWhy);
    steps.push_back(std::move(step));
  }
  return "";
}

static string pressKey(const json &value) {
  static const regex pageKey("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}");
  if (!value.is_string())
    return {};
  const auto &key = value.get_ref<const string &>();
  return key.size() == 36 && regex_match(key, pageKey) ? key : "";
}

optional<LivePage> livePage(const json &result) {
  static const regex origins(R"(https?://[a-z0-9.-]{1,253}(:[0-9]{1,5})?)");
  if (!result.is_object() || result.value("isError", json(false)) != false)
    return nullopt;
  const auto found = result.find("structuredContent");
  if (found == result.end() || !found->is_object())
    return nullopt;
  LivePage page{stringAt(*found, "origin"), stringAt(*found, "document"),
                pressKey(found->value("pressPage", json()))};
  if (page.origin.size() > 300 || !regex_match(page.origin, origins) ||
      page.document.empty() || page.document.size() > 128)
    return nullopt;
  // The same site written another way would miss the person's setting for it.
  if (page.origin.ends_with(page.origin.starts_with("https:") ? ":443" : ":80"))
    return nullopt;
  return page;
}

// Why the window can't choose an entry, with the names there are if none has the
// one that was asked for. They're the page's words.
static string notChosen(const PageStep &step, const json &choice) {
  const string reason = choice.is_object() ? stringAt(choice, "reason") : "";
  const string in = " in " + step.role + " " + json(siteText(step.name, 120)).dump();
  if (reason == "same_name")
    return "There's more than one entry with that name" + in +
           ", so Skink can't tell them apart. Ask the user to choose it.";
  if (reason == "already")
    return "That entry is already chosen" + in + ". Leave that action out.";
  if (reason == "not_list")
    return "That's no plain drop-down list:" + in.substr(3) +
           ". Click it instead, and look at the page again to see its entries.";
  if (reason == "is_list")
    return "That's the list itself, not one entry in it, so nothing says "
           "which entry a click would land on:" + in.substr(3) +
           ". Use choose with the entry's own name instead.";
  if (reason == "takes_several")
    return "More than one entry can be chosen" + in +
           ". Ask the user to choose there themselves.";
  if (reason != "no_entry")
    return "The entry" + in + " couldn't be checked. Ask the user to choose there "
           "themselves.";
  const json names = choice.value("names", json());
  string listed;
  size_t told = 0;
  if (names.is_array())
    for (const auto &name : names) {
      const string one = name.is_string() ? siteText(name.get<string>(), kMostEntry) : "";
      if (one.empty())
        continue;
      if (listed.size() + one.size() > kMostNames)
        break;
      listed += (listed.empty() ? "" : "; ") + one;
      ++told;
    }
  const auto count = choice.find("count");
  const size_t all = count != choice.end() && count->is_number_unsigned() ? count->get<size_t>() : told;
  if (listed.empty())
    return "There's nothing to choose" + in + " now.";
  return "No entry" + in + " has that name. The entries are, in the site's own "
         "words: " + listed + (all > told ? "; and " + to_string(all - told) + " more" : "") +
         ". Use one of these names exactly. If an earlier action fills this "
         "list, do that one first.";
}

string describeSteps(const json &result, vector<PageStep> &steps) {
  const auto &found = result.at("structuredContent");
  const auto targets = found.find("targets");
  if (targets == found.end() || !targets->is_array() ||
      targets->size() != steps.size())
    return "The page couldn't be checked.";
  string missing, unchosen;
  const json empties = found.value("empty", json());
  const json arounds = found.value("around", json());
  const json contexts = found.value("pressContexts", json());
  const json holding = found.value("holds", json());
  const json choices = found.value("choices", json());
  for (size_t i = 0; i < steps.size(); ++i) {
    const auto &target = (*targets)[i];
    auto &step = steps[i];
    step.empty.clear();
    step.holds = holding.is_array() && i < holding.size() && holding[i].is_string()
                     ? siteText(holding[i].get<string>(), 60)
                     : "";
    const auto &around = arounds.is_array() && i < arounds.size() && arounds[i].is_string()
                             ? arounds[i].get_ref<const string &>() : string{};
    step.around = siteText(around, 400);
    // Check before siteText strips brackets from the redaction marker. If it
    // was hidden or shortened, don't use surrounding words as identity.
    step.pressContext = around.size() < 400 && around.find("[private]") == string::npos &&
                                contexts.is_array() && i < contexts.size()
                            ? pressKey(contexts[i]) : "";
    if (empties.is_array() && i < empties.size() && empties[i].is_array())
      for (const auto &name : empties[i])
        if (name.is_string() && step.empty.size() < 5)
          step.empty.push_back(siteText(name.get<string>(), 60));
    if (!target.is_object() || stringAt(target, "role").empty()) {
      missing += (missing.empty() ? "" : ", ") + step.ref;
      continue;
    }
    step.target = target;
    step.role = shorten(stringAt(target, "role"), 64);
    step.name = shorten(stringAt(target, "name"), step.act == "choose" ? kMostEntry : 256);
    step.under = shorten(stringAt(target, "under"), 160);
    step.select = target.value("select", false) == true;
    const auto count = [&](const char *key) {
      const auto it = target.find(key);
      return it != target.end() && it->is_number_integer()
                 ? clamp(it->get<int>(), 1, 1000000)
                 : 1;
    };
    step.alike = count("alike");
    step.nth = count("nth");
    step.near = siteText(stringAt(target, "near"), 80);
    // A private list says nothing about its entries: neverTypes() leaves it to
    // the person.
    if (step.act == "choose" && !neverTypes(step)) {
      step.entry = shorten(stringAt(target, "option"), kMostEntry);
      step.group = shorten(stringAt(target, "group"), kMostEntry);
      if (unchosen.empty() && (blank(step.entry) || stringAt(target, "list").empty()))
        unchosen = "Action " + to_string(i + 1) + ": " +
                   notChosen(step, choices.is_array() && i < choices.size() ? choices[i] : json());
    }
    // A click has to land on one entry: a real <select>'s own listbox names
    // none. A page's own role="listbox" on something else isn't one, and
    // choose() can't act on it, so only a real list is refused this way: the
    // model would otherwise have no way to do what it was asked at all. A
    // card's or code's list is left to the person either way, so that's said
    // first.
    if (step.act == "click" && step.role == "listbox" && step.select &&
        !neverTypes(step) && unchosen.empty())
      unchosen = "Action " + to_string(i + 1) + ": " +
                 notChosen(step, json({{"reason", "is_list"}}));
    // The window reads these from the page's structure. What it doesn't say,
    // or says in a way this doesn't know, asks.
    const auto structural = [&](const char *key) {
      const auto it = target.find(key);
      if (it != target.end() && *it == false)
        return;
      const bool known =
          it != target.end() && (*it == "form" || *it == "sensitive");
      const string found = known ? it->get<string>() : "unchecked";
      if (ranges::find(step.alwaysAsks, found) == step.alwaysAsks.end())
        step.alwaysAsks.push_back(found);
    };
    // Space and Enter on a button click it, Enter in a form's field sends the
    // form, and choosing or moving an arrow in a list can too.
    if (step.act == "click" || step.act == "choose" || step.key == "Space" ||
        step.key == "Enter" || step.key.starts_with("Arrow"))
      structural("clickAlwaysAsks");
    if (step.key == "Enter")
      structural("enterAlwaysAsks");
    // A line break can send in a chat box or a rich editor.
    if (step.text.find_first_of("\r\n") != string::npos)
      step.alwaysAsks.push_back("lineBreak");
  }
  return missing.empty()
             ? unchosen
             : "Nothing on the page now matches: " + missing +
                   ". Take a fresh webpane_snapshot and use refs from it.";
}
optional<ButtonPress> buttonPress(const LivePage &page, const PageStep &step) {
  // A successful key event doesn't necessarily activate a button. Match only
  // clicks on a named button whose description hasn't been shortened.
  if (step.pressPage.empty() || step.act != "click" || step.role != "button" ||
      step.name.empty())
    return nullopt;
  const auto whole = [](const string &text) {
    return text.find("…") == string::npos && text.find("[private]") == string::npos;
  };
  const auto intact = [&](const char *field, const string &shown) {
    const auto it = step.target.find(field);
    return it != step.target.end() && *it == shown && whole(shown);
  };
  const auto sameCount = [&](const char *field, int count) {
    const auto it = step.target.find(field);
    return it != step.target.end() && it->is_number_integer() && *it == count;
  };
  if (!intact("name", step.name) || !intact("under", step.under) ||
      !sameCount("alike", step.alike) || !sameCount("nth", step.nth) ||
      step.nth > step.alike)
    return nullopt;
  if (step.alike > 1) {
    // Row words must distinguish it. The ordinal can change when rows move.
    if (step.near.empty() || !intact("near", step.near))
      return nullopt;
  } else if (step.pressContext.empty()) {
    return nullopt;
  }
  return ButtonPress{page.origin, step.pressPage, step.name, step.under,
                     step.alike > 1 ? step.near : step.pressContext, step.alike};
}

bool DeniedPress::same(const DeniedPress &other) const {
  // An older window gives no key for the address, and not every button has one
  // for what's around it.
  const bool samePage = page.empty() || other.page.empty()
                            ? document == other.document
                            : page == other.page;
  return samePage && origin == other.origin && role == other.role &&
         name == other.name && under == other.under && near == other.near &&
         around == other.around &&
         (context.empty() || other.context.empty() || context == other.context);
}

optional<DeniedPress> deniedPress(const LivePage &page, const PageStep &step) {
  // Enter and Space press a button as a click does. In a field they don't.
  const bool presses =
      step.act == "click" || ((step.key == "Enter" || step.key == "Space") &&
                              (step.role == "button" || step.role == "link"));
  if (!presses || step.name.empty())
    return nullopt;
  string near;
  if (step.alike > 1) {
    // Only the words in its row tell it apart: its number changes as rows move.
    near = stringAt(step.target, "near");
    if (near.empty() || near.find("[private]") != string::npos)
      return nullopt;
  }
  return DeniedPress{page.origin, step.pressPage, page.document, step.role,
                     step.name,   step.under,     near,          step.around,
                     step.pressContext};
}

bool effectAsks(const string &effect) { return effect != "none"; }
bool alwaysAsks(const PageStep &step) {
  return step.doubted || effectAsks(step.effect) || !step.alwaysAsks.empty();
}

bool neverTypes(const PageStep &step) {
  // An arrow moves a list, such as the month a card runs out. A click in one
  // whose entries all show chooses the one under it.
  const bool edits = step.act == "type" || step.act == "choose" ||
                     (step.act == "click" &&
                      (step.role == "listbox" || step.role == "option")) ||
                     step.key == "Space" ||
                     step.key == "Backspace" || step.key == "Delete" ||
                     step.key.starts_with("Arrow");
  // A field the window doesn't vouch for counts as one.
  const auto it = step.target.find("secret");
  return edits && (it == step.target.end() || *it != false);
}

bool tooLongEntry(const PageStep &step) {
  // The list and group are shown beside the entry. None may be cut.
  return step.act == "choose" &&
         (characters(step.name) > kMostEntryShown ||
          characters(step.entry) > kMostEntryShown ||
          characters(step.group) > kMostEntryShown);
}

json question(const LivePage &page, const vector<PageStep> &steps) {
  json shown = json::array();
  for (const auto &step : steps) {
    json one = step.request();
    one.erase("ref");
    if (step.act == "choose")
      one["option"] = step.entry; // as the page has it
    one["browser"] = {{"alwaysAsks", step.alwaysAsks}};
    one["page"] = {
        {"role", step.role}, {"name", step.name}, {"under", step.under}};
    one["agent"] = {{"why", step.why}, {"effect", step.effect}};
    one["page"]["ref"] = step.ref; // for the window, to outline it
    if (!step.holds.empty())
      one["page"]["holds"] = step.holds;
    if (step.act == "choose" && !step.group.empty())
      one["page"]["group"] = step.group;
    if (step.alike > 1) {
      one["page"]["alike"] = step.alike;
      one["page"]["nth"] = step.nth;
      one["page"]["near"] = step.near;
    }
    if (!step.empty.empty())
      one["page"]["empty"] = step.empty;
    if (!step.guess.empty())
      one["agent"]["guess"] = step.guess;
    if (step.repeat)
      one["repeat"] = true;
    shown.push_back(std::move(one));
  }
  return {{"kind", "actions"},
          {"browser", {{"origin", page.origin}}},
          {"steps", std::move(shown)}};
}

static const char *whyNot(const string &reason) {
  static const array<pair<string_view, const char *>, 13> known = {{
      {"bad_value", "the box doesn't take that. A date is written 2027-01-14 "
                    "and a time 14:30"},
      {"needs_keyboard", "it takes a real key press, which only the user can "
                         "make. Tell them exactly which step is left for them"},
      {"private", "it's a password or card field, which only the user fills "
                  "in. Tell them exactly which one"},
      {"covered", "something else on the page, like a banner, dialog or menu, "
                  "is on top of it"},
      {"unfocused", "the page moved the typing focus somewhere else"},
      {"unfocusable", "the page doesn't let it take the keyboard"},
      {"stale", "the page changed, or the element is gone"},
      {"changed", "the element there is no longer the one it was"},
      {"disabled", "it is disabled"},
      {"not_text", "it isn't a text field"},
      {"now_asks", "the page changed the form around it, so it now needs the "
                   "user's OK"},
      {"unsent", "it was never sent to the page"},
      {"hidden", "the user isn't looking at this task's page, and Skink only "
                 "acts on a page they can see. Tell them to open this task for it"},
  }};
  for (const auto &[key, words] : known)
    if (key == reason)
      return words;
  return nullptr;
}
StepEnd endFor(const string &reason) {
  return whyNot(reason) ? StepEnd::Not : StepEnd::Unknown;
}
string skipped(const string &reason) {
  if (const char *known = whyNot(reason))
    return known;
  return "it couldn't be confirmed, so it may or may not have happened; tell "
         "the user rather than trying another way";
}

// The page's words on one line, with nothing that could close the quotes
// around them or turn the text after them around. Empty if nothing shows.
static string cleanName(const string &words) {
  static const array<string_view, 22> out = {
      "\u0085", "\u00ad", "\u200b", "\u2060", "\ufeff",
      "\"",     "\u201c", "\u201d", "\u201e", "\u201f", "\u200e",
      "\u200f", "\u061c", "\u202a", "\u202b", "\u202c", "\u202d",
      "\u202e", "\u2066", "\u2067", "\u2068", "\u2069"};
  string name = oneLine(words);
  for (const string_view line : {"\u2028", "\u2029"})
    for (size_t at; (at = name.find(line)) != string::npos;)
      name.replace(at, line.size(), " ");
  for (const auto mark : out)
    for (size_t at; (at = name.find(mark)) != string::npos;)
      name.erase(at, mark.size());
  string clean;
  for (const char c : name)
    if (c != ' ' || (!clean.empty() && clean.back() != ' '))
      clean += c;
  // Letters nobody can see, which a model reads all the same: each is four
  // bytes, and these are the first two.
  for (size_t at; (at = clean.find("\xf3\xa0")) != string::npos;)
    clean.erase(at, 4);
  while (!clean.empty() && clean.back() == ' ')
    clean.pop_back();
  return clean;
}
static string quoted(const string &words, size_t limit = 120) {
  const string clean = cleanName(words);
  return clean.empty() ? "" : "\u201c" + shorten(clean, limit) + "\u201d";
}

static string quoted(const PageStep &step) {
  // A list to choose in has a name of at most 80 characters, shown in full:
  // that may take more than 120 bytes.
  const string name = quoted(step.name, step.act == "choose" ? kMostEntry : 120);
  if (name.empty()) {
    // The page can say this too, so only one plain word of it is repeated.
    static const regex plain("[a-z]{1,20}");
    const string role = regex_match(step.role, plain) ? step.role : "control";
    return (string_view("aeiou").find(role[0]) == string::npos ? "a " : "an ") +
           role + " with no name";
  }
  return name;
}

string stepLine(const PageStep &step, StepEnd end) {
  const string on = quoted(step);
  if (end == StepEnd::Left)
    return "Left " + on + " alone";
  const bool typed = step.act == "type", pressed = step.act == "press",
             chose = step.act == "choose";
  const string key = step.key == "ArrowUp"      ? "the up arrow"
                     : step.key == "ArrowDown"  ? "the down arrow"
                     : step.key == "ArrowLeft"  ? "the left arrow"
                     : step.key == "ArrowRight" ? "the right arrow"
                                                : step.key;
  // Already limited to 80 characters, which may take more than 120 bytes.
  const string entry = chose ? quoted(step.entry, kMostEntry) : "";
  const string shown = entry.empty() ? (end == StepEnd::Not ? "anything" : "something") : withGroup(entry, quoted(step.group, kMostEntry));
  const string what = typed ? " in " + on : chose ? " " + shown + " in " + on : pressed ? " " + key + " in " + on : " " + on;
  if (end == StepEnd::Doing)
    return (typed ? "Typing" : chose ? "Choosing" : pressed ? "Pressing" : "Clicking") + what;
  if (end == StepEnd::Done)
    return (typed ? "Typed" : chose ? "Chose" : pressed ? "Pressed" : "Clicked") + what;
  return (end == StepEnd::Not ? "Couldn't " : "Tried to ") +
         string(typed ? "type" : chose ? "choose" : pressed ? "press" : "click") + what;
}

string leftLine(const PageStep &step, size_t left, bool ran) {
  if (left < 2)
    return stepLine(step, StepEnd::Left);
  return ran ? "Left the other " + to_string(left) + " alone"
             : "Left " + to_string(left) + " things alone";
}

string notDoneYet(const SkippedSteps &steps, size_t most) {
  if (steps.empty())
    return {};
  string out = "Not done yet: ";
  const size_t end = min(steps.size(), most);
  for (size_t i = 0; i < end; ++i)
    out += (i == 0 ? "" : ", ") + steps[i].label;
  return out + (steps.size() > end ? " and " + to_string(steps.size() - end) + " more." : ".");
}

string quotedName(const PageStep &step) { return quoted(step); }

static string actionWords(const PageStep &step) {
  if (step.act == "click")
    return "press " + quoted(step);
  // This is Skink's answer, kept for later messages. What was chosen stays out
  // of it.
  if (step.act == "choose")
    return "choose anything in " + quoted(step);
  return stepLine(step, StepEnd::Not).substr(string("Couldn't ").size());
}

SkippedSteps skippedSteps(const vector<PageStep> &steps, size_t from) {
  SkippedSteps result;
  for (size_t i = from; i < steps.size(); ++i) {
    const auto &step = steps[i];
    result.push_back({cleanName(step.name), quoted(step), actionWords(step)});
  }
  return result;
}

string didNotTry(const SkippedSteps &original, const SkippedSteps &extra) {
  // Leave room for at least one new control within the three-name limit.
  vector<string> parts;
  for (const auto &step : original)
    if (!step.name.empty() && parts.size() < (extra.empty() ? 3u : 2u))
      parts.push_back(step.action);
  if (parts.empty())
    return notDoneYet(extra);
  const size_t room = 3 - parts.size();
  const size_t others = original.size() - parts.size();
  if (others)
    parts.push_back(others == 1 ? "do the other step"
                                : "do the other " + to_string(others) + " steps");
  string out = "Skink didn't ";
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i)
      out += parts.size() == 2 ? " or " : i + 1 == parts.size() ? ", or " : ", ";
    out += parts[i];
  }
  out += ".";
  if (!extra.empty())
    out += "\n\n" + notDoneYet(extra, room);
  return out;
}

string didNot(const PageStep &step, bool pageChanged) {
  const string what = actionWords(step);
  return pageChanged ? "The page changed, so Skink didn't " + what + "."
                     : "Skink couldn't " + what + ". Nothing was done.";
}

string yoursToFill(const vector<string> &names) {
  string all;
  for (const auto &name : names)
    all += (all.empty() ? "" : ", ") + name;
  return "Skink never types passwords, codes or card numbers, so " +
         (names.size() == 1 ? all + " is yours to fill in."
                            : "these are yours to fill in: " + all + ".");
}
