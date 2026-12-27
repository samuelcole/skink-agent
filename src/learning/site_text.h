#pragma once
#include <string>
#include <string_view>
#include <vector>

// A site's own llms.txt (llmstxt.org), and the pages it links to. It's the
// site's text: untrusted, never saved, and never copied into a learned guide.
// A long one is split, never cut: the model sees an index of its parts and
// loads the one it needs.
//
// From goose's ui/desktop/src/acp/agentMaps.ts (SKK-98, SKK-100).

struct TextPart {
  std::string text, description;
};
// Parts of at most `size` characters, split at headings where it can be.
// Joined with the line breaks between them, they hold everything.
std::vector<TextPart> splitText(const std::string &text, size_t size = 8000);

// Between <<< and >>> lines that the text can't close or imitate.
std::string framedText(const std::string &text);

// What a model sees when it reaches the site: all of it if it fits in `room`,
// otherwise its summary and the index of its parts.
std::string shownSiteText(const std::string &text, size_t room = 6000);

// One page as webpane_guide_read answers: whole if it's one part, else the
// index, or the part asked for (from 1). Empty if there's no such part.
std::string siteTextPage(const std::string &text, const std::string &link, int part = 0);

// The address on this site that a text links to, or empty. Only a link the
// site itself wrote can be loaded, so a model can't put words of its own, or
// something it remembers, in an address.
std::string linkedHere(const std::string &text, const std::string &origin,
                       const std::string &from, const std::string &link);
