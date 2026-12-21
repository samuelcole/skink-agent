#include "preferences.h"
#include "agent/check.h"
#include "platform/platform.h"
#include "tasks.h"
#include <ctime>
#include <fstream>
#include <regex>
using namespace std;
using json = nlohmann::json;

static string now() {
  time_t t = time(nullptr);
  tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &t);
#else
  gmtime_r(&t, &utc);
#endif
  char stamp[32];
  strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &utc);
  return stamp;
}

void Preferences::open(const string &root) {
  require(!root.empty());
  file = nativePath(root) / "preferences" / "preferences.json";
}

// A fresh store has an identifier (minted once, kept for every later
// revision) but no values yet. Never persisted until the first replace().
json Preferences::load() const {
  if (!filesystem::exists(file)) {
    auto identifier = TaskLog::mintIdentifier();
    return {{"version", 1},
            {"revision", 0},
            {"identifier", identifier},
            {"updated_at", now()},
            {"values", json::object()}};
  }
  require(filesystem::file_size(file) <= 128 * 1024);
  auto doc = json::parse(ifstream(file));
  require(doc.at("version") == 1 && doc.at("revision").is_number_unsigned() &&
          doc.at("identifier").is_string() && doc.at("values").is_object());
  return doc;
}

json Preferences::read() const {
  json result;
  // Mints and persists the identifier on the very first read, not only on
  // the first replace(): "minted once, kept for every later revision"
  // means once overall, not once per unwritten call. Without this, two
  // reads before any replace() could otherwise each mint their own.
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    if (!filesystem::exists(file))
      saveStore(file, doc.dump());
    result = {{"revision", doc.at("revision")},
              {"identifier", doc.at("identifier")},
              {"updated_at", doc.at("updated_at")},
              {"values", doc.at("values")}};
  });
  return result;
}

static bool validKey(const string &key) {
  static const regex pattern("[a-z][a-zA-Z0-9.]{0,63}");
  return regex_match(key, pattern);
}

// A brief, auto-releasing lock (not Permissions' process-held lockStore):
// preferences are read and written from the long-running main process too,
// possibly more than once, so the lock must not outlive this one call.
json Preferences::replace(const json &request) const {
  json result;
  withFileLock(file.parent_path(), [&] {
    auto doc = load();
    require(request.at("revision") == doc.at("revision"));
    require(request.at("values").is_object());
    for (const auto &[key, value] : request.at("values").items())
      require(validKey(key));
    auto values = request.at("values");
    require(values.dump().size() <= 64 * 1024);
    doc["values"] = values;
    doc["revision"] = doc.at("revision").get<uint64_t>() + 1;
    doc["updated_at"] = now();
    saveStore(file, doc.dump());
    result = {{"revision", doc.at("revision")},
              {"identifier", doc.at("identifier")},
              {"updated_at", doc.at("updated_at")},
              {"values", doc.at("values")}};
  });
  return result;
}
