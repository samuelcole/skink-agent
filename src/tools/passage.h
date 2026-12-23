#pragma once
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

// The exact passage Skink pointed at on a page, kept beside its completed
// pages__webpane_point tool call: see README's Task records.
namespace passage {
constexpr size_t kMaxText = 8000; // bytes: the browser allows 2,000 characters, in any script
constexpr size_t kMaxUrl = 2048;  // bytes
constexpr size_t kMaxSite = 256;  // bytes: tool_call's own site cap.

// text: non-empty, at most kMaxText bytes and without the mark for a part left
// out of a long page, or the whole passage is unusable.
// site is url's own host, winning over a stored site that disagrees; a
// confusable url leaves out both. url: kept only through sanitizeUrl.
std::optional<nlohmann::json> sanitize(const nlohmann::json &raw);

// http(s) with a real host, no confusable character or sign-in before the
// path, no query string; the fragment is dropped.
std::optional<std::string> sanitizeUrl(const std::string &url);
} // namespace passage
