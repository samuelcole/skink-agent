#pragma once
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// What the agent was given from memory never goes to a page, a site's own
// server or a search service. These checks find recalled text in a tool call.
//
// Accepted limits: a paraphrase isn't literal text, so it isn't caught, and
// neither is a memory split across several arguments.

// The part of a call that leaves this computer. name is the full tool name.
nlohmann::json outboundArguments(const std::string &name,
                                 const nlohmann::json &args,
                                 const std::vector<std::string> &recalled);

// Whether value holds a recalled text, or a long enough run of one. Words the
// user typed in this chat are theirs to send, so they don't count.
bool disclosesMemory(const nlohmann::json &value,
                     const std::vector<std::string> &recalled,
                     const std::vector<std::string> &typed);

// Whether a recalled text names this page or one above it, whatever query or
// fragment either has. A site's home page says nothing, so it never counts. Nor
// does an address the person typed in this chat as well.
bool namesRecalledPage(const std::string &url, const std::vector<std::string> &recalled,
                       const std::vector<std::string> &typed);

// Whether a recalled text names any page of this site, or of the site this one
// is part of.
bool namesRecalledSite(const std::string &url, const std::vector<std::string> &recalled);

inline constexpr const char *disclosureRefusal =
    "Refused: this call would send something from your memory to a page or a "
    "search service.";
