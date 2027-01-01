#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>

std::filesystem::path nativePath(std::string_view utf8);
// The reverse. path::string() on Windows throws for a character outside the
// system's code page, such as one in the user's name.
std::string utf8Path(const std::filesystem::path &path);
// An environment variable as UTF-8, or empty. getenv on Windows loses
// characters outside the system's code page.
std::string environmentVariable(const char *name);
void initializePlatform();
// Throws StoreInUse if another process has it.
// Keep the lock until exit only if opening the store succeeds.
void lockStore(const std::filesystem::path &directory,
               const std::function<void()> &openStore = {});
struct StoreInUse : std::runtime_error {
  StoreInUse() : std::runtime_error("Another process is using this store") {}
};
// Deletes a file if it exists.
void removeFile(const std::filesystem::path &path);
void renameFile(const std::filesystem::path &from, const std::filesystem::path &to);
// Thrown by saveStore (and whatever it calls) when the device is full,
// told apart from any other save failure.
struct NoSpace : std::runtime_error {
  NoSpace() : std::runtime_error("No space left on device") {}
};
void saveStore(const std::filesystem::path &path, const std::string &data);
// Write and flush a temporary file without publishing it yet.
void prepareStore(const std::filesystem::path &tmp, const std::string &data);

// Appends one line to a file, creating it with owner-only permissions (like
// saveStore) if it doesn't exist yet. Creates the parent directory too.
// Without create, a file that isn't there is an error.
void appendStore(const std::filesystem::path &path, const std::string &line,
                 bool create = true);

// Best-effort private diagnostic. Lock the file itself across processes and
// start it over before appending would exceed 16 KiB.
void appendDiagnostic(const std::filesystem::path &path, std::string_view line);

// Runs critical() while holding an exclusive, cross-process file lock on
// "lock" inside directory, releasing it before returning (or on throw).
// Unlike lockStore (held for the process's whole lifetime), this is safe to
// call more than once from the same long-running process.
// Returns false, with nothing done, if it doesn't wait and the lock is taken.
bool withFileLock(const std::filesystem::path &directory,
                  const std::function<void()> &critical, bool waits = true);
// The same for work that can be skipped: false, without running critical(), if
// something else holds the lock.
inline bool tryFileLock(const std::filesystem::path &directory,
                        const std::function<void()> &critical) {
  return withFileLock(directory, critical, false);
}

// Free system memory and whether the OS reports it as under pressure. Reads
// the real platform state, unless SKINK_TEST_MEMORY_STATE names a file
// holding "<available-bytes> <0|1>", read fresh on every call (test-only).
struct MemoryState {
  std::uint64_t available;
  bool pressured;
};
MemoryState memoryState();

// Test-only rendezvous: if envVar names an existing FIFO, blocks until a
// test opens it for writing and sends one byte, then returns. A no-op
// (returns immediately) if envVar is unset, so this is inert, compiled
// in, in every build. Lets a test land deterministically inside a single
// named race window in production code, without any production sleep.
void testGate(const char *envVar);

// A local model's estimated footprint does not fit in free memory. Carries
// the decimal byte figures for both startup reporting and a JSON-RPC error.
struct MemoryRefusal : std::runtime_error {
  std::uint64_t required, available;
  MemoryRefusal(std::uint64_t required, std::uint64_t available)
      : std::runtime_error("Not enough free memory for the local model"),
        required(required), available(available) {}
};

// The local model's file is missing. Thrown in place of a generic failure
// only while SKINK_BACKGROUND_LOAD is active; off, a plain runtime_error.
struct ModelMissing : std::runtime_error {
  ModelMissing() : std::runtime_error("Select a local GGUF model") {}
};
