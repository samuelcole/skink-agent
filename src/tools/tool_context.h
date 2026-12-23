#pragma once
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// A retry without conversation history must not broaden the request.
template <class Calls>
bool matchesControl(const Calls &calls, const std::string &action) {
  if (calls.size() != 1 || calls.front().name != "pages__browser_control")
    return false;
  const auto args =
      nlohmann::json::parse(calls.front().arguments, nullptr, false);
  return args == nlohmann::json{{"action", action}};
}

namespace excerpt_detail {

constexpr std::string_view kOmittedMarker = "\n[remaining tool output omitted]";
constexpr std::string_view kGapMarker = "\n\n[part of the page left out]";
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
// Split at line breaks (and, within a long paragraph, at sentence ends) into
// pieces; score each by the question's words, weighted by how rare that word
// is across the whole page (a word in most pieces, like "the", counts for
// nothing); keep every matching piece first, best-scoring first, then give
// each a neighbor on either side for context with whatever's left, in page
// order, alongside the page's own start, within budget, marking every gap
// "[part of the page left out]" (including after the last piece kept, if the
// page goes on past it). No word of the question appears anywhere past the
// start kept for free: the start alone, the same wording a plain cut uses,
// so the model always knows when it hasn't seen the rest.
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
    // The worst case (a gap marker on both sides) is reserved every time: an
    // adjacent piece costs less than this in practice, never more, so the
    // final size never needs to be rechecked afterward.
    const size_t add = pieces[i].size() + kGapMarker.size();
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

  bool anyMatch = false;
  for (size_t i : order) {
    if (score[i] <= 0)
      break; // stable_sort keeps the rest, all zero, in page order after this
    anyMatch = true;
  }
  if (!anyMatch)
    return flatCut(text, limit);
  // Every matching piece first, so a tight budget never lets a neighbor, or
  // even the page's own start, crowd out the answer it was only ever meant
  // to sit beside or orient around.
  for (size_t i : order) {
    if (score[i] <= 0)
      break;
    tryKeep(i);
  }
  tryKeep(0); // the page's own start, with whatever's left
  for (size_t i : order) {
    if (score[i] <= 0)
      break;
    if (i > 0)
      tryKeep(i - 1);
    tryKeep(i + 1);
  }

  std::string out = header;
  bool first = true;
  for (size_t i = 0; i < pieces.size(); ++i) {
    if (!kept[i])
      continue;
    if (!first)
      out += (i > 0 && kept[i - 1]) ? "\n\n" : std::string(kGapMarker) + "\n\n";
    out += pieces[i];
    first = false;
  }
  if (!kept.back())
    out += std::string(kGapMarker);
  return out;
}

// The transcript keeps the full tool result. Give the local model an index
// instead of repeating each chapter's URL, paragraph range and metadata.
inline std::string toolContext(const std::string &name,
                               const std::string &text,
                               const std::string &question = "") {
  using json = nlohmann::json;
  constexpr size_t limit = 12288;
  if (name.ends_with("_page__outline_tale") ||
      name == "pages__linked__outline_tale") {
    auto outline = json::parse(text, nullptr, false);
    if (outline.is_object() && outline.contains("sections") &&
        outline.at("sections").is_array()) {
      size_t chapter = 0;
      std::string index =
          "Chapters numbered in reading order. Title and anchor ID:\n";
      for (const auto &section : outline.at("sections")) {
        if (!section.is_object() || !section.contains("id") ||
            !section.at("id").is_string())
          continue;
        const auto &id = section.at("id");
        std::string row;
        if (id.get_ref<const std::string &>().starts_with("chapter-"))
          row = "Chapter " + std::to_string(++chapter) + " ";
        if (section.contains("title") && section.at("title").is_string())
          row += section.at("title").dump() + " ";
        row += id.dump();
        if (index.size() + row.size() + 1 > limit)
          return index + "[remaining sections omitted]";
        index += row + "\n";
      }
      return index;
    }
  }
  if (text.size() <= limit)
    return text;
  if (name == "pages__webpane_read")
    return excerptPage(text, question, limit);
  return excerpt_detail::flatCut(text, limit);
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

// The relay can return a book without opening a pane. Only an actual visible
// navigation can supersede this result, even if a later highlight succeeds.
struct ReaderOutcome {
  bool remoteOnly = false;
  void observe(const std::string &name, bool failed, const std::string &text) {
    if (failed)
      return;
    if (name == "pages__linked__open_reader" &&
        text.starts_with("Remote reader result only."))
      remoteOnly = true;
    else if (name == "pages__webpane_open" || name.ends_with("_page__go_to"))
      remoteOnly = false;
  }
};
