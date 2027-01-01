#pragma once
#include <optional>
#include <string>

// A page that stands between Skink and a site until a person proves they're
// one: a CAPTCHA, or a "verifying your browser" page. Skink never tries to
// pass one. The person, looking at the same pane, can.
//
// The address and title are enough to tell. A page that fakes one gains
// nothing but a request that the person look at it.
bool isBotCheck(const std::string &url, const std::string &title);

// Whether the page a tool reported is a bot check, or nothing if the result
// doesn't say which page is showing. Only the browser's own tools are
// believed: a site's tool can answer whatever it likes. `savedPage`, when
// present, is browser metadata, never the tool's own result.
std::optional<bool> showsBotCheck(const std::string &tool,
                                 const std::string &result,
                                 const std::string &savedPage = {});

// After a check clears, a saved tool's own answer still applies; the check
// page's address and title need a fresh read. Built-in tools pass no answer.
std::string botCheckMovedOnReply(const std::string &toolAnswer);

// Whether a call does something to the page that's showing, rather than
// looking at it or leaving it.
bool actsOnPage(const std::string &tool);

inline constexpr const char *botCheckReply =
    "This site wants a person to prove they're one before it shows the page, "
    "so that part is yours. The check is on the page beside the chat. Once "
    "it's done, say so and Skink will carry on.";
inline constexpr const char *botCheckRefusal =
    "Refused: the page was last seen showing a check that only a person may "
    "pass. Read the page again first. If the check is still there, ask the "
    "user to solve it.";
