#pragma once
#include "memory/site_privacy.h"
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Tools Skink writes for a site that offers none: a WebMCP tool definition and
// the body of an async JavaScript function of `input`. From goose's
// ui/desktop/src/acp/siteTools.ts.
//
// Nothing here rests on anyone reading the code, or on what the AI says a tool
// does. A tool is one the person is asked about on every run, unless the
// window's own reader proves that it can only read.

inline constexpr const char *kSaveTopic = "pages__webpane_map_save";
inline constexpr const char *kSaveTool = "pages__webpane_tool_save";
inline constexpr const char *kRunTool = "pages__webpane_tool_run";
constexpr size_t kMostSavedTools = 12;
// One that failed this often running isn't offered until it's mended.
constexpr int kMostToolFailures = 3;

// A tool as an AI sent it, checked into shape: {name, description, inputSchema,
// code, destructive, readsOnly, source}. Null if it isn't one, with the reason
// in `problem`, worded for the AI. It never repeats a value back.
nlohmann::json parseSiteTool(const nlohmann::json &sent, const PersonalTerms &terms,
                             std::string &problem);

// Adds a tool, or replaces the one with its name. False if the site has 12:
// none is dropped to make room.
bool putSiteTool(nlohmann::json &tools, const nlohmann::json &tool);

// What an AI sees of them until it runs one. The site's own tools come first,
// and one of Skink's with the same name is left out. Empty if there are none.
std::string siteToolIndex(const nlohmann::json &tools, const std::vector<std::string> &sites, bool writing = false);
std::string siteToolInputs(const nlohmann::json &tool);

// Whether the site offers one with this name itself, so Skink's isn't used.
bool siteHasTool(const std::vector<std::string> &sites, const std::string &name);

// Counts failed runs in a row. One that works clears them.
void noteToolRun(nlohmann::json &tools, const std::string &name, bool worked);
