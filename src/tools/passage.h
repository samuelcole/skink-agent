#pragma once
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

// The exact passage Skink pointed at on a page, kept beside its completed
// pages__webpane_point tool call: see README's Task records.
namespace passage {
constexpr size_t kMaxText = 2000; // bytes
constexpr size_t kMaxUrl = 2048;  // bytes
constexpr size_t kMaxSite = 256;  // bytes: tool_call's own site cap.

// text: non-empty, at most kMaxText bytes, or the whole passage is unusable.
// site: kept as given if short enough, else worked out from url; url: kept
// only through sanitizeUrl. Either can be left out of the result.
std::optional<nlohmann::json> sanitize(const nlohmann::json &raw);

// http(s) with a real host, no backslash or control character before the
// path, no user name, password or query string; the fragment is dropped.
std::optional<std::string> sanitizeUrl(const std::string &url);
} // namespace passage
