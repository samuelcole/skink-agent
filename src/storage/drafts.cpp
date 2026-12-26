#include "drafts.h"
#include "agent/check.h"
#include "platform/platform.h"
#include <fstream>
using namespace std;
using json = nlohmann::json;

void Drafts::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "items" / "drafts.json";
}

json Drafts::load() const {
  try {
    if (!filesystem::exists(file))
      return {{"version", 1}, {"items", json::object()}};
    ifstream in(file, ios::binary);
    // A read cut short by an I/O error leaves JSON that doesn't parse.
    auto doc = json::parse(in);
    require(doc.at("version") == 1 && doc.at("items").is_object());
    require(!doc.contains("new") || doc.at("new").is_string());
    for (const auto &text : doc.at("items"))
      require(text.is_string());
    return doc;
  } catch (const exception &) {
    throw DraftsUnreadable("Cannot read the unsent words: " + utf8Path(file));
  }
}

json Drafts::read() const {
  auto doc = load();
  json words = {{"items", doc.at("items")}};
  if (doc.contains("new"))
    words["new"] = doc.at("new");
  return words;
}

void Drafts::set(const string &id, const string &text) const {
  // Longer than an item's own text may be: a reply can hold a pasted page.
  require(text.size() <= 65536 && text.find('\0') == string::npos);
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    auto &box = id.empty() ? doc : doc.at("items");
    const string key = id.empty() ? "new" : id;
    if (box.value(key, "") == text)
      return;
    if (text.empty())
      box.erase(key);
    else
      box[key] = text;
    saveStore(file, doc.dump());
  });
}

void Drafts::remove(const vector<string> &ids) const {
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    size_t gone = 0;
    for (const auto &id : ids)
      gone += doc.at("items").erase(id);
    if (gone)
      saveStore(file, doc.dump());
  });
}
