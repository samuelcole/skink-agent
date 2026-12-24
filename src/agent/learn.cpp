#include "agent/session.h"
#include "tools/disclosure.h"
#include <chrono>
using namespace std;
using json = nlohmann::json;

namespace {
// The page a browser tool reported. The browser says where it is ahead of
// anything the page says, so a page can't claim to be another site.
struct ShownPage {
  string address, title;
};
ShownPage shownPage(const string &tool, const string &result) {
  if (tool == "pages__webpane_open") {
    const auto body = json::parse(result, nullptr, false);
    if (body.is_object() && body.contains("url") && body.at("url").is_string())
      return {body.at("url"), body.contains("title") && body.at("title").is_string()
                                  ? body.at("title").get<string>()
                                  : ""};
    return {};
  }
  if (tool != "pages__webpane_read")
    return {};
  constexpr string_view url = "\n\nURL: ", title = "\n\nTitle: ",
                        body = "\n\nPage text:\n";
  const size_t at = result.find(url), start = result.find(body);
  if (at == string::npos || start == string::npos || start < at)
    return {};
  const auto line = [&](size_t from) {
    return result.substr(from, result.find('\n', from) - from);
  };
  const size_t name = result.find(title, at);
  return {line(at + url.size()), name < start ? line(name + title.size()) : ""};
}
} // namespace

// Where an open ended up, or nothing if the site answered with an error.
string openedPage(const string &result) {
  const auto body = json::parse(result, nullptr, false);
  if (!body.is_object())
    return {};
  const auto status = body.find("status");
  if (status != body.end() && status->is_number() && status->get<double>() >= 400)
    return {};
  return shownPage("pages__webpane_open", result).address;
}

bool noSuchPage(const string &result) {
  const auto body = json::parse(result, nullptr, false);
  if (!body.is_object() || !body.contains("status"))
    return false;
  return body.at("status") == 404 || body.at("status") == 410;
}

bool siteGuidesOn() { return environmentVariable("SKINK_SITE_GUIDES") == "1"; }

string Session::siteNotes(const string &tool, const string &text) {
  if (!siteGuidesOn())
    return {};
  const auto shown = shownPage(tool, text);
  const string site = siteOrigin(shown.address);
  if (site.empty() || (tool == "pages__webpane_open" && openedPage(text).empty()))
    return {};
  if (tool == "pages__webpane_open")
    siteTrace.open(shown.address, shown.title);
  else
    siteTrace.read(shown.address, shown.title);
  // Once for each visit to a site in a turn.
  if (site == guidedSite)
    return {};
  guidedSite = site;
  return siteGuides.shown(site);
}

// After a turn that finished. The first time steps work, learning makes no
// model call. When they repeat, the model is asked whether it found what was
// asked, and then, if there's more to it than reading a page, for what the
// steps don't show. On trial, so only where SKINK_SITE_GUIDES is 1.
void Session::learnSites(Provider &provider, const string &question,
                         const vector<common_chat_msg> &messages) {
  if (!siteGuidesOn() || stopped ||
      live.at(sid).denied || botChecks.contains(sid) || !terminalReply.empty())
    return;
  const auto answer = find_if(messages.rbegin(), messages.rend(), [](const auto &m) {
    return m.role == "assistant" && !m.content.empty();
  });
  if (answer == messages.rend())
    return;
  try {
    PersonalTerms terms;
    {
      lock_guard<mutex> guard(userWordsGuard);
      terms = userWords[sid].terms;
    }
    const auto recalled = live.at(sid).recalledTexts;
    const auto learned = siteGuides.learn(
        siteTrace, terms, false,
        [&](const string &text) { return !disclosesMemory(json(text), recalled, {}); });
    // At most one question after a turn, for the first workflow that repeated.
    for (const auto &site : learned) {
      if (site.repeated.empty())
        continue;
      common_chat_msg check;
      check.role = "user";
      check.content = foundRequest(question, answer->content);
      const auto word = provider.generate({sid, {check}, {}, {}, true});
      if (stopped)
        return;
      if (!siteGuides.settle(site.origin, site.repeated, saysFound(word.content)))
        return;
      auto asked = messages;
      compactResults(asked);
      common_chat_msg note;
      note.role = "user";
      note.content = siteGuides.topicRequest(site.origin, site.repeated);
      if (note.content.empty())
        return;
      asked.push_back(note);
      vector<common_chat_tool> tools;
      for (const auto &tool : catalog)
        tools.push_back(page(tool)->get_definition());
      const auto began = chrono::steady_clock::now();
      const auto reply = provider.generate({sid, asked, tools, {}, true});
      const auto took = chrono::duration_cast<chrono::milliseconds>(
          chrono::steady_clock::now() - began);
      if (stopped)
        return;
      const string refused =
          siteGuides.takeTopic(site.origin, site.repeated, reply.content, terms);
      siteGuides.note(json{{"site", site.origin}, {"workflow", site.repeated},
                           {"model", provider.name}, {"asked", note.content},
                           {"replied", reply.content}, {"notSaved", refused},
                           {"milliseconds", took.count()}}
                          .dump(-1, ' ', false, json::error_handler_t::replace));
      return;
    }
  } catch (...) {
    // The answer stands, and a later turn can still teach this.
  }
}
