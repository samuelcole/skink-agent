#pragma once
#include <nlohmann/json.hpp>
#include <string>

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
