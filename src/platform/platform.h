#pragma once
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

std::filesystem::path nativePath(std::string_view utf8);
// An environment variable as UTF-8, or empty. getenv on Windows loses
// characters outside the system's code page.
std::string environmentVariable(const char *name);
void initializePlatform();
void lockStore(const std::filesystem::path &directory);
void saveStore(const std::filesystem::path &path, const std::string &data);

// Free system memory and whether the OS reports it as under pressure. Reads
// the real platform state, unless SKINK_TEST_MEMORY_STATE names a file
// holding "<available-bytes> <0|1>", read fresh on every call (test-only).
struct MemoryState {
  std::uint64_t available;
  bool pressured;
};
MemoryState memoryState();

// A local model's estimated footprint does not fit in free memory. Carries
// the decimal byte figures for both startup reporting and a JSON-RPC error.
struct MemoryRefusal : std::runtime_error {
  std::uint64_t required, available;
  MemoryRefusal(std::uint64_t required, std::uint64_t available)
      : std::runtime_error("Not enough free memory for the local model"),
        required(required), available(available) {}
};
