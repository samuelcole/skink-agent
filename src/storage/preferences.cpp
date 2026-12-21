#include "preferences.h"
#include "agent/check.h"
#include "platform/platform.h"
#include "tasks.h"
#include <ctime>
#include <fstream>
#include <iostream>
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

namespace {
json freshDefaults() {
  auto identifier = TaskLog::mintIdentifier();
  return {{"version", 1},
          {"revision", 0},
          {"identifier", identifier},
          {"updated_at", now()},
          {"values", json::object()}};
}
} // namespace

// A fresh store has an identifier (minted once, kept for every later
// revision) but no values yet. Never persisted until the first replace().
//
// A file that exists but won't parse, or doesn't have the shape this
// store writes (truncated by a crash mid-write, or hand-edited) is
// treated the same as a missing file: revision 0, with a freshly minted
// identifier, rather than a store that refuses every later read and
// write forever. A later replace() at revision 0 then writes a clean
// document over it, the same as it would over a store that never
// existed. That is only ever a verdict on bytes this call actually
// read, though: an I/O failure reading an otherwise-present file
// (permission denied, too many open files, a mid-read error) means the
// real document was never seen at all, and must never be confused with
// one that was and turned out invalid - it throws here, uncaught,
// rather than risk a later replace() silently overwriting real data
// this call only failed to read. Likewise, a document whose "version"
// is higher than this build understands is a real error, never
// "invalid": overwriting it at revision 0 could lose fields a newer
// build wrote that this one has no way to know to keep.
json Preferences::load() const {
  if (!filesystem::exists(file))
    return freshDefaults();
  ifstream in(file, ios::binary);
  if (!in)
    throw runtime_error("Cannot open preferences file: " + file.string());
  // A1: istreambuf_iterator stops handing back bytes the same way at a
  // genuine EOF and at a read error partway through - both just stop.
  // tellg() on this same open file, before reading, says how many bytes
  // a clean read should produce; fewer than that is a real I/O failure,
  // never "the file happened to be short", and must throw rather than
  // be read as though that partial content were the whole document.
  in.seekg(0, ios::end);
  auto expected = in.tellg();
  in.seekg(0, ios::beg);
  if (expected < 0)
    throw runtime_error("Cannot read preferences file: " + file.string());
  string bytes((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
  if (in.bad() || static_cast<streamoff>(bytes.size()) != expected)
    throw runtime_error("Cannot read preferences file: " + file.string());
  json doc;
  try {
    doc = json::parse(bytes);
  } catch (...) {
    // Doesn't even parse: there's no readable "version" to protect
    // either, so still safe to default past, whatever its size.
    cerr << "skink-agent: preferences file is invalid, treating it as "
            "revision 0: "
         << file.string() << endl;
    return freshDefaults();
  }
  if (doc.is_object() && doc.contains("version") &&
      doc.at("version").is_number() && doc.at("version").get<double>() > 1)
    throw runtime_error("preferences file version is newer than this build "
                        "understands: " +
                        file.string());
  // R1: checked only once this is already known not to be a newer
  // version this build must never overwrite - never before that, which
  // used to let a document over 128 KB (one a newer build legitimately
  // grew past that size) be defaulted past unread, version and all.
  if (bytes.size() > 128 * 1024) {
    cerr << "skink-agent: preferences file is invalid (too large), "
            "treating it as revision 0: "
         << file.string() << endl;
    return freshDefaults();
  }
  try {
    require(doc.at("version") == 1 && doc.at("revision").is_number_unsigned() &&
            doc.at("identifier").is_string() && doc.at("values").is_object() &&
            doc.at("updated_at").is_string());
    return doc;
  } catch (...) {
    cerr << "skink-agent: preferences file is invalid, treating it as "
            "revision 0: "
         << file.string() << endl;
    return freshDefaults();
  }
}

// Not actually const: a first read can mint and persist the file's
// identifier (see below), a real side effect on disk even though it
// never touches this object's own in-memory state.
json Preferences::read() {
  // No lock is needed just to read a file that's already there: nothing
  // here mutates it, so load() alone answers, and any failure it throws
  // (A8: a real I/O error, not a shape problem) propagates exactly as
  // thrown. The lock below is only for the mint-and-persist-once race
  // when the file doesn't exist yet - two reads landing before any
  // replace() - so it's taken only for that, never as a path a real
  // file's read error could be caught and retried past into defaults.
  if (filesystem::exists(file)) {
    auto doc = load();
    return {{"revision", doc.at("revision")},
            {"identifier", doc.at("identifier")},
            {"updated_at", doc.at("updated_at")},
            {"values", doc.at("values")}};
  }
  json result;
  // Mints and persists the identifier on the very first read, not only on
  // the first replace(): "minted once, kept for every later revision"
  // means once overall, not once per unwritten call. Without this, two
  // reads before any replace() could otherwise each mint their own.
  try {
    withFileLock(file.parent_path(), [&] {
      auto doc = load();
      if (!filesystem::exists(file))
        saveStore(file, doc.dump());
      result = {{"revision", doc.at("revision")},
                {"identifier", doc.at("identifier")},
                {"updated_at", doc.at("updated_at")},
                {"values", doc.at("values")}};
    });
  } catch (...) {
    // A read-only store (no writable directory for the lock file, a
    // read-only filesystem) still answers a read: the defaults, just
    // never persisted. Only a replace actually needs to write. The file
    // still doesn't exist (checked above), so this retried load() can
    // only ever mint fresh defaults, never surface a real file's read
    // error a second time: there is no real file here to fail reading.
    auto doc = load();
    result = {{"revision", doc.at("revision")},
              {"identifier", doc.at("identifier")},
              {"updated_at", doc.at("updated_at")},
              {"values", doc.at("values")}};
  }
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
    // A clean document, not doc mutated in place: an older file (from
    // before "rev" was dropped) could still carry one, and mutating doc
    // rather than rebuilding it would silently carry that stale field
    // forward into the new revision forever.
    json clean = {{"version", 1},
                  {"revision", doc.at("revision").get<uint64_t>() + 1},
                  {"identifier", doc.at("identifier")},
                  {"updated_at", now()},
                  {"values", values}};
    saveStore(file, clean.dump());
    result = {{"revision", clean.at("revision")},
              {"identifier", clean.at("identifier")},
              {"updated_at", clean.at("updated_at")},
              {"values", clean.at("values")}};
  });
  return result;
}
