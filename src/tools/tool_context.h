#pragma once
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The browser's own controls for the page on show.
inline constexpr const char *kControl = "pages__browser_control";

// A retry without conversation history must not broaden the request.
template <class Calls>
bool matchesControl(const Calls &calls, const std::string &action) {
  if (calls.size() != 1 || calls.front().name != kControl)
    return false;
  const auto args =
      nlohmann::json::parse(calls.front().arguments, nullptr, false);
  return args == nlohmann::json{{"action", action}};
}

namespace excerpt_detail {

constexpr std::string_view kOmittedMarker = "\n[remaining tool output omitted]";
constexpr std::string_view kGapMarker = "\n\n[part of the page left out]";
constexpr std::string_view kBreak = "\n\n";
// A piece this big or smaller survives whole; a bigger one is split further
// (see splitLong) so no single piece can crowd out the rest of the budget.
constexpr size_t kMaxPieceLen = 1200;

inline std::string utf8SafeCut(const std::string &s, size_t limit) {
  if (s.size() <= limit)
    return s;
  size_t end = limit;
  while (end > 0 && (s[end] & 0xc0) == 0x80)
    --end;
  return s.substr(0, end);
}

// A plain cut with the same wording main's flat truncate always used, so a
// fallback here never leaves the model thinking it saw the whole page.
inline std::string flatCut(const std::string &text, size_t limit) {
  return utf8SafeCut(text, limit) + std::string(kOmittedMarker);
}

// Word tokens: a run of ASCII alnum, or any byte from a multi-byte UTF-8
// sequence (0x80 and up), treated as a letter without decoding it — good
// enough to keep an accented word (such as "café") whole and to score by.
// A language with no spaces between words (Chinese, Japanese) still turns
// into one long token per run of such text, with no useful word boundary:
// such a page falls back to its own start, like one with no match at all.
inline std::vector<std::string> words(const std::string &s) {
  std::vector<std::string> out;
  std::string word;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c >= 0x80) {
      word += static_cast<char>(c >= 0x80 ? c : std::tolower(c));
    } else if (!word.empty()) {
      out.push_back(std::move(word));
      word.clear();
    }
  }
  if (!word.empty())
    out.push_back(std::move(word));
  return out;
}

// Splits on runs of one or more newlines, dropping anything empty. This
// doesn't know what a real paragraph is; innerText() sometimes puts one
// blank line between them and sometimes two, so either reads the same way.
inline std::vector<std::string> rawParagraphs(const std::string &body) {
  std::vector<std::string> out;
  size_t i = 0, n = body.size();
  while (i < n) {
    while (i < n && body[i] == '\n')
      ++i;
    size_t start = i;
    while (i < n && body[i] != '\n')
      ++i;
    if (i > start)
      out.push_back(body.substr(start, i - start));
  }
  return out;
}

// A piece over kMaxPieceLen is cut into smaller ones, at a sentence end
// where one falls near the cut, so a single long paragraph can never push
// everything else (or, kept as piece 0, itself) out of the budget.
inline std::vector<std::string> splitLong(const std::string &piece) {
  if (piece.size() <= kMaxPieceLen)
    return {piece};
  std::vector<std::string> out;
  size_t start = 0;
  while (start < piece.size()) {
    size_t end = std::min(start + kMaxPieceLen, piece.size());
    if (end < piece.size()) {
      size_t cut = std::string::npos;
      for (size_t i = end; i > start; --i) {
        if ((piece[i - 1] == '.' || piece[i - 1] == '!' || piece[i - 1] == '?') &&
            (i == piece.size() || piece[i] == ' ' || piece[i] == '\n')) {
          cut = i; // the sentence end nearest the target cut point
          break;
        }
      }
      if (cut != std::string::npos && cut > start)
        end = cut;
    }
    while (end > start && end < piece.size() && (piece[end] & 0xc0) == 0x80)
      --end;
    if (end <= start)
      end = std::min(start + kMaxPieceLen, piece.size());
    out.push_back(piece.substr(start, end - start));
    start = end;
    while (start < piece.size() && piece[start] == ' ')
      ++start;
  }
  return out;
}

inline std::vector<std::string> paragraphs(const std::string &body) {
  std::vector<std::string> out;
  for (auto &p : rawParagraphs(body))
    for (auto &part : splitLong(p))
      out.push_back(std::move(part));
  return out;
}

} // namespace excerpt_detail

// A page's own text (the part of webpane_read's result after "Page text:\n"),
// cut to fit `limit` bytes total without losing whatever answers `question`.
// Pieces are scored by the question's words, rarer ones counting more. Kept, in
// this order while there's room: the best match, the page's start, the best
// match's neighbors, then other matches, each followed by its neighbors.
// Ordinary words match most of a page, so those come last. Every gap is marked.
// With no match, it's a plain cut.
inline std::string excerptPage(const std::string &text,
                                const std::string &question, size_t limit) {
  using namespace excerpt_detail;
  constexpr std::string_view marker = "Page text:\n";
  const auto markerPos = text.find(marker);
  if (markerPos == std::string::npos)
    return flatCut(text, limit);
  const std::string header = text.substr(0, markerPos + marker.size());
  const std::string body = text.substr(markerPos + marker.size());
  // Budget for the body reserves room for a trailing gap marker up front,
  // so it's never discovered too late to fit.
  if (header.size() + kGapMarker.size() >= limit)
    return flatCut(text, limit);
  const size_t budget = limit - header.size() - kGapMarker.size();

  auto pieces = paragraphs(body);
  if (pieces.empty())
    return flatCut(text, limit);

  std::unordered_map<std::string, size_t> pieceCount;
  std::vector<std::unordered_set<std::string>> pieceWords(pieces.size());
  for (size_t i = 0; i < pieces.size(); ++i) {
    auto w = words(pieces[i]);
    pieceWords[i].insert(w.begin(), w.end());
    for (const auto &word : pieceWords[i])
      ++pieceCount[word];
  }
  auto qWords = words(question);
  std::unordered_set<std::string> qDistinct(qWords.begin(), qWords.end());

  // A word in most of the page, like "the" or "page" itself, says almost
  // nothing about which piece to keep; one in only a few pieces says a lot.
  // A smooth weight (the classic log(N/count), zero exactly when a word is
  // in every piece) rather than a hard cutoff, so a word like "time" that's
  // merely common, not universal, still counts for something, and a page
  // with only a few pieces can still score at all.
  std::vector<double> score(pieces.size(), 0.0);
  const double totalPieces = static_cast<double>(pieces.size());
  for (size_t i = 0; i < pieces.size(); ++i) {
    for (const auto &w : qDistinct) {
      if (!pieceWords[i].count(w))
        continue;
      auto it = pieceCount.find(w);
      if (it == pieceCount.end() || it->second == 0 ||
          it->second >= pieces.size())
        continue;
      score[i] += std::log(totalPieces / static_cast<double>(it->second));
    }
  }

  std::vector<bool> kept(pieces.size(), false);
  size_t used = 0;
  auto tryKeep = [&](size_t i) {
    if (i >= pieces.size() || kept[i])
      return;
    // As if every piece had a gap before it, so the result always fits.
    const size_t add = pieces[i].size() + kGapMarker.size() + kBreak.size();
    if (used + add > budget)
      return;
    kept[i] = true;
    used += add;
  };
  std::vector<size_t> order(pieces.size());
  for (size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  std::stable_sort(order.begin(), order.end(),
                    [&](size_t a, size_t b) { return score[a] > score[b]; });

  if (score[order.front()] <= 0)
    return flatCut(text, limit);
  const auto keepNeighbors = [&](size_t i) {
    if (i > 0)
      tryKeep(i - 1);
    tryKeep(i + 1);
  };
  tryKeep(order.front());
  tryKeep(0);
  for (size_t i : order) {
    if (score[i] <= 0)
      break;
    tryKeep(i);
    if (kept[i])
      keepNeighbors(i);
  }

  std::string out = header;
  bool gap = false;
  for (size_t i = 0; i < pieces.size(); ++i) {
    if (!kept[i]) {
      gap = true;
      continue;
    }
    if (gap)
      out += kGapMarker;
    if (gap || i > 0)
      out += kBreak;
    out += pieces[i];
    gap = false;
  }
  if (!kept.back())
    out += kGapMarker;
  return out;
}

// For a long table, prefer a numbered index of all rows to the first few
// complete records. Never infer an item's position from its identifier.
// Fall back to plain text for ambiguous shapes or expensive projections.
inline std::string rowIndex(const std::string &text, size_t limit) {
  using json = nlohmann::json;
  if (text.size() > 512 * 1024)
    return {};
  auto data = json::parse(text, nullptr, false);
  const auto &rows = data.is_object() && data.size() == 1 ? *data.begin() : data;
  if (!rows.is_array() || rows.size() < 2 || rows.size() > 1000)
    return {};
  // Bound the number of cells even when every row has different keys.
  std::map<std::string, size_t> widths;
  std::string header = "Rows in order, starting at 1. Columns:";
  if (data.is_object())
    header = json(data.begin().key()).dump() + ":\n" + header;
  size_t size = header.size() + 1, number = 0;
  for (const auto &row : rows) {
    size += std::to_string(++number).size() + 2; // colon and newline
    if (!row.is_object())
      return {};
    for (const auto &[key, value] : row.items()) {
      if (key.size() > 100 || !value.is_primitive() || value.is_number_float())
        return {};
      widths[key] += value.dump().size() - 1; // replace the missing-cell dash
      if (widths.size() > 32)
        return {};
    }
  }
  // Measure once, including a space and dash for each missing cell.
  // Drop whole columns, widest first; never shift a value into another column.
  for (auto &[key, bytes] : widths) {
    bytes += rows.size() * 2;
    size += bytes + json(key).dump().size() + 1;
  }
  std::string omitted;
  while (size > limit && !widths.empty()) {
    if (omitted.empty())
      size += std::string_view("\nColumns omitted:").size();
    auto widest = std::max_element(widths.begin(), widths.end(),
                                   [](const auto &a, const auto &b) {
                                     return a.second < b.second;
                                   });
    size -= widest->second;
    omitted += " " + json(widest->first).dump();
    widths.erase(widest);
  }
  if (widths.empty())
    return {};
  for (const auto &[key, bytes] : widths)
    header += " " + json(key).dump();
  if (!omitted.empty())
    header += "\nColumns omitted:" + omitted;
  std::string out = header + "\n";
  size_t pos = 0;
  for (const auto &row : rows) {
    out += std::to_string(++pos) + ":";
    for (const auto &[key, bytes] : widths)
      out += row.contains(key) ? " " + row.at(key).dump() : " -";
    out += "\n";
    if (out.size() > limit)
      return {};
  }
  return out;
}

// The transcript keeps the full tool result.
inline constexpr const char *kUnconfirmed = "Skink can't tell from the page if that worked.";
inline constexpr size_t kContextBytes = 12288;
inline std::string toolContext(const std::string &name,
                               const std::string &text,
                               const std::string &question = "",
                               size_t limit = kContextBytes) {
  if (text.size() <= limit)
    return text;
  if (name.starts_with("pages__linked__") ||
      name.find("_page__") != std::string::npos) {
    if (auto index = rowIndex(text, limit); !index.empty())
      return index;
    return excerpt_detail::flatCut(text, limit - excerpt_detail::kOmittedMarker.size());
  }
  if (name == "pages__webpane_read")
    return excerptPage(text, question, limit);
  return excerpt_detail::flatCut(text, limit);
}

// Count the note when fitting columns, not after. A wide column repeating
// the same identifier several times can otherwise crowd out the row number.
inline std::string siteContext(const std::string &name, const std::string &text,
                               const std::string &observation = {}) {
  constexpr std::string_view note =
      "\n[Skink's note: The site's tool answered. That doesn't show "
      "that anything on the page changed. If the person asked for "
      "something to happen, say that you asked the site to do it "
      "and that you can't tell whether it worked, unless a later "
      "look at the page shows it. Go by what the page shows.]";
  auto context = toolContext(name, text, "", kContextBytes - note.size() - observation.size());
  context += note;
  context += observation;
  return context;
}

// Keep the newest result intact and preserve tool-call IDs and roles. A byte
// budget bounds repeated large reads without guessing the model's tokenizer.
template <class Messages> void compactResults(Messages &messages) {
  size_t remaining = 24576;
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    if (it->role != "tool")
      continue;
    if (it->content.size() > remaining) {
      it->content = "[Earlier tool result omitted]";
    } else {
      remaining -= it->content.size();
    }
  }
}

// An online AI gets a page whole each time it looks. Sent again with every
// request, twenty looks at one page would cost the person twenty pages, so an
// older look gives way to a newer one at the same address, and of other pages
// only as much stays as two long ones take. Parts of one long look belong together. Only what's sent is
// shortened: the history keeps everything.
inline constexpr const char *kOldLook =
    "[Skink's note: an earlier look at a page, left out because it's old. Look "
    "again if you need it.]";
template <class Messages> void dropOldLooks(Messages &messages) {
  size_t room = 120000;
  std::vector<std::string> whole, parts;
  const auto in = [](const auto &list, const std::string &key) {
    return std::find(list.begin(), list.end(), key) != list.end();
  };
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    if (it->role != "tool" || (it->tool_name != "pages__webpane_snapshot" &&
                               it->tool_name != "pages__webpane_read"))
      continue;
    // Skink's window writes these lines, before anything of the page's.
    const std::string head = it->content.substr(0, 1500);
    const auto url = head.find("\n\nURL: ");
    if (url == std::string::npos)
      continue; // nothing was read
    const auto end = head.find('\n', url + 2);
    const std::string page =
        it->tool_name + head.substr(url, end == std::string::npos ? end : end - url);
    const std::string next =
        end == std::string::npos ? "" : head.substr(end, 40);
    const auto digits = next.find_first_not_of("0123456789", 7);
    const bool part = next.starts_with("\n\nPart ") && digits != std::string::npos;
    const bool first = whole.empty() && parts.empty(); // the newest always stays
    if (in(whole, page) || (!first && it->content.size() > room)) {
      it->content = kOldLook;
      continue;
    }
    room -= std::min(room, it->content.size());
    if (part) {
      const std::string which = page + next.substr(0, digits);
      if (in(parts, which))
        it->content = kOldLook;
      else
        parts.push_back(which);
    } else {
      whole.push_back(page);
    }
  }
}
