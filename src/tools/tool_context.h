#pragma once
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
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

inline std::string utf8SafeCut(const std::string &s, size_t limit) {
  if (s.size() <= limit)
    return s;
  size_t end = limit;
  while (end > 0 && (s[end] & 0xc0) == 0x80)
    --end;
  return s.substr(0, end);
}

// Lowercased alnum runs. Good enough for scoring; no need for real language
// rules here, since rareness (not meaning) is what picks a piece.
inline std::vector<std::string> words(const std::string &s) {
  std::vector<std::string> out;
  std::string word;
  for (unsigned char c : s) {
    if (std::isalnum(c)) {
      word += static_cast<char>(std::tolower(c));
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
inline std::vector<std::string> paragraphs(const std::string &body) {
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

} // namespace excerpt_detail

// A page's own text (the part of webpane_read's result after "Page text:\n"),
// cut to fit `limit` bytes total without losing whatever answers `question`.
// Split at line breaks into pieces; score each by the question's words,
// weighted by how rare that word is across the whole page (a word in every
// piece, like "the", counts for almost nothing); keep the best-scoring
// pieces, each with a neighbor on either side for context, in page order,
// alongside the page's own start, within budget, marking every gap "[part
// of the page left out]". No word of the question appears anywhere past the
// start kept for free: nothing here says more than a plain cut would.
inline std::string excerptPage(const std::string &text,
                                const std::string &question, size_t limit) {
  using namespace excerpt_detail;
  constexpr std::string_view marker = "Page text:\n";
  const auto markerPos = text.find(marker);
  if (markerPos == std::string::npos || markerPos + marker.size() >= limit)
    return utf8SafeCut(text, limit) + "\n[remaining tool output omitted]";
  const std::string header = text.substr(0, markerPos + marker.size());
  const std::string body = text.substr(markerPos + marker.size());
  const size_t budget = limit - header.size();

  auto pieces = paragraphs(body);
  if (pieces.empty())
    return header + utf8SafeCut(body, budget);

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

  // A word in most of the page, like "the" or "page" itself, says nothing
  // about which piece to keep: only a word confined to a minority of the
  // page counts as a signal at all.
  std::vector<double> score(pieces.size(), 0.0);
  for (size_t i = 0; i < pieces.size(); ++i) {
    for (const auto &w : qDistinct) {
      if (!pieceWords[i].count(w))
        continue;
      auto it = pieceCount.find(w);
      if (it == pieceCount.end() || it->second == 0 ||
          it->second * 4 > pieces.size())
        continue;
      score[i] += 1.0 / static_cast<double>(it->second);
    }
  }

  std::vector<bool> kept(pieces.size(), false);
  size_t used = 0;
  auto tryKeep = [&](size_t i) {
    if (i >= pieces.size() || kept[i])
      return;
    const size_t add = pieces[i].size() + 2; // +2 for a "\n\n" joiner
    if (used + add > budget)
      return;
    kept[i] = true;
    used += add;
  };
  tryKeep(0); // the page's own start, always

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
    if (i > 0)
      tryKeep(i - 1);
    tryKeep(i);
    tryKeep(i + 1);
  }
  if (!anyMatch)
    return header + utf8SafeCut(body, budget);

  std::string out = header;
  bool first = true;
  for (size_t i = 0; i < pieces.size(); ++i) {
    if (!kept[i])
      continue;
    if (!first)
      out += (i > 0 && kept[i - 1]) ? "\n\n" : "\n\n[part of the page left out]\n\n";
    out += pieces[i];
    first = false;
  }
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
  auto end = limit;
  while ((text[end] & 0xc0) == 0x80)
    --end;
  return text.substr(0, end) + "\n[remaining tool output omitted]";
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
