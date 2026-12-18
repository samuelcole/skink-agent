#pragma once
#include <nlohmann/json.hpp>
#include <string>

// A retry without conversation history must not broaden the request.
template <class Calls>
bool matchesControl(const Calls &calls, const std::string &action) {
  if (calls.size() != 1 || calls.front().name != "pages__browser_control")
    return false;
  const auto args =
      nlohmann::json::parse(calls.front().arguments, nullptr, false);
  return args == nlohmann::json{{"action", action}};
}

// The transcript keeps the full tool result. Give the local model an index
// instead of repeating each chapter's URL, paragraph range and metadata.
inline std::string toolContext(const std::string &name,
                               const std::string &text) {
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
