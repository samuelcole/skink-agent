#include "platform/platform.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <uv.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>

#include <sddl.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <string>
#endif

#ifndef _WIN32
namespace {
// Plain fsync only asks the OS to hand the data to the drive; on macOS
// that call can return before the drive's own cache has actually
// written it out, so a power loss right after can still lose it.
// F_FULLFSYNC asks the drive to flush that cache too. Fall back to a
// plain fsync only when F_FULLFSYNC itself isn't available at all on
// this filesystem (ENOTSUP, or EINVAL from some that report it that way
// instead) - never for any other failure, which is this call's own and
// must be reported as one, not quietly answered with the weaker
// guarantee instead.
bool fullSync(int fd) {
#ifdef __APPLE__
  if (fcntl(fd, F_FULLFSYNC) == 0)
    return true;
  if (errno != ENOTSUP && errno != EINVAL)
    return false;
#endif
  return fsync(fd) == 0;
}
} // namespace
#endif

std::filesystem::path nativePath(std::string_view utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string utf8Path(const std::filesystem::path &path) {
  auto bytes = path.u8string();
  return {bytes.begin(), bytes.end()};
}

namespace {
#ifdef _WIN32
bool diskFull(DWORD error) {
  return error == ERROR_DISK_FULL || error == ERROR_HANDLE_DISK_FULL;
}
#endif

// Another program, such as a virus scanner, can be reading a file, and Windows
// won't replace or delete it until it's closed. Wait up to two seconds.
void whenClosed(const std::function<void(std::error_code &)> &change) {
  std::error_code error;
  change(error);
#ifdef _WIN32
  for (int tries = 0;
       tries < 40 && (error.value() == ERROR_ACCESS_DENIED ||
                      error.value() == ERROR_SHARING_VIOLATION);
       ++tries) {
    Sleep(50);
    change(error);
  }
#endif
  if (error == std::errc::no_space_on_device)
    throw NoSpace();
  if (error)
    throw std::runtime_error("Cannot change a stored file");
}
} // namespace

void removeFile(const std::filesystem::path &path) {
  whenClosed([&](std::error_code &error) {
    std::filesystem::remove(path, error);
  });
}

std::string environmentVariable(const char *name) {
  size_t size = 32768;
  std::string value(size, '\0');
  if (uv_os_getenv(name, value.data(), &size) != 0)
    return {};
  value.resize(size);
  return value;
}

void initializePlatform() {
#ifdef __linux__
  // Linux libuv inherits unrelated launcher descriptors, including sparse ones.
  closefrom(3);
#endif
  uv_disable_stdio_inheritance();
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#else
  umask(0077);
  std::signal(SIGPIPE, SIG_IGN);
#endif
}

// The process serves a single store. Keep the non-inherited lock until exit.
void lockStore(const std::filesystem::path &directory,
               const std::function<void()> &openStore) {
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error == std::errc::no_space_on_device)
    throw NoSpace();
  if (error)
    throw std::runtime_error("Cannot create store directory");
  auto path = directory / "chats.json.lock";
#ifdef _WIN32
  // A virus scanner can have it open for a moment too, so wait as whenClosed
  // does before calling it another process's.
  HANDLE handle;
  for (int tries = 0;
       (handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                             nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                             nullptr)) == INVALID_HANDLE_VALUE;
       ++tries) {
    if (diskFull(GetLastError()))
      throw NoSpace();
    if (GetLastError() != ERROR_SHARING_VIOLATION)
      throw std::runtime_error("Cannot secure or lock chat store");
    if (tries == 40)
      throw StoreInUse();
    Sleep(50);
  }
#else
  int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0 && errno == ENOSPC)
    throw NoSpace();
  if (fd < 0)
    throw std::runtime_error("Cannot open chat store lock");
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const bool taken = errno == EWOULDBLOCK;
    close(fd);
    if (taken)
      throw StoreInUse();
    throw std::runtime_error("Cannot lock chat store");
  }
#endif
  try {
    if (openStore)
      openStore();
  } catch (...) {
#ifdef _WIN32
    CloseHandle(handle);
#else
    close(fd);
#endif
    throw;
  }
}

// A stale temporary file can remain after a forced exit. Never follow it or
// rely on its permissions, even when the caller supplied an existing directory.
void saveStore(const std::filesystem::path &path, const std::string &data) {
  auto tmp = path;
  tmp += ".tmp";
  prepareStore(tmp, data);
  renameFile(tmp, path);
}

void prepareStore(const std::filesystem::path &tmp, const std::string &data) {
  removeFile(tmp);
#ifdef _WIN32
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
    throw std::runtime_error("Cannot create store permissions");
  SECURITY_ATTRIBUTES attrs{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &attrs, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  const DWORD createError = file == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  LocalFree(descriptor);
  if (file == INVALID_HANDLE_VALUE) {
    if (diskFull(createError))
      throw NoSpace();
    throw std::runtime_error("Cannot create chat file");
  }
  DWORD written = 0;
  // Flushed to disk before the rename below: without it, a power loss
  // right after rename() can still leave the file it pointed at holding
  // only whatever the OS had actually written through by then - zero
  // bytes, on a bad day - even though rename() itself succeeded.
  // A short write or an oversized buffer doesn't set the last error.
  DWORD saveError = ERROR_SUCCESS;
  if (data.size() > MAXDWORD)
    saveError = ERROR_FILE_TOO_LARGE;
  else if (!WriteFile(file, data.data(), static_cast<DWORD>(data.size()),
                      &written, nullptr))
    saveError = GetLastError();
  else if (written != data.size())
    saveError = ERROR_WRITE_FAULT;
  else if (!FlushFileBuffers(file))
    saveError = GetLastError();
  const DWORD closeError = CloseHandle(file) ? ERROR_SUCCESS : GetLastError();
  if (saveError || closeError) {
    if (diskFull(saveError) || diskFull(closeError))
      throw NoSpace();
    throw std::runtime_error("Cannot save chat");
  }
#else
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) {
    if (errno == ENOSPC)
      throw NoSpace();
    throw std::runtime_error("Cannot create chat file");
  }
  int writeError = 0;
  size_t pos = 0;
  while (pos < data.size()) {
    auto n = write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      writeError = n < 0 ? errno : EIO;
      break;
    }
    pos += n;
  }
  // See the Windows branch above: flushed before the rename below, not
  // after, so a power loss can never leave the renamed-to path holding
  // less than what this call reported as saved. fullSync, not a plain
  // fsync: on macOS, fsync alone can return before the drive's own
  // cache has actually written the data out.
  if (!writeError && !fullSync(fd))
    writeError = errno;
  const int closeError = close(fd) == 0 ? 0 : errno;
  if (writeError || closeError) {
    if (writeError == ENOSPC || closeError == ENOSPC)
      throw NoSpace();
    throw std::runtime_error("Cannot save chat");
  }
#endif
}

void renameFile(const std::filesystem::path &from, const std::filesystem::path &path) {
  whenClosed([&](std::error_code &error) {
    std::filesystem::rename(from, path, error);
  });
#ifndef _WIN32
  // The rename itself - the directory entry now pointing at this data,
  // not the data itself - is only durable once the directory holding it
  // is flushed too: best-effort, since there's nothing left to correct
  // if this one fails (the file's own content is already flushed above,
  // so a crash right here can lose at most the rename, not corrupt
  // anything).
  if (int dir = open(path.parent_path().c_str(), O_RDONLY); dir >= 0) {
    fullSync(dir);
    close(dir);
  }
#endif
}

// A stale temporary file can remain after a forced exit; see saveStore.
// Unlike saveStore, this appends rather than replacing, so it can't use the
// same create-new-then-rename trick: the file is opened (and created, with
// owner-only permissions, if missing) and written to directly.
void appendStore(const std::filesystem::path &path, const std::string &data,
                 bool create) {
  std::filesystem::create_directories(path.parent_path());
#ifdef _WIN32
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
    throw std::runtime_error("Cannot create task log permissions");
  SECURITY_ATTRIBUTES attrs{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  HANDLE file =
      CreateFileW(path.c_str(), FILE_APPEND_DATA | FILE_READ_DATA,
                 FILE_SHARE_READ, &attrs, create ? OPEN_ALWAYS : OPEN_EXISTING,
                 FILE_ATTRIBUTE_NORMAL, nullptr);
  LocalFree(descriptor);
  if (file == INVALID_HANDLE_VALUE)
    throw std::runtime_error("Cannot open task log");
  // See the POSIX branch: close off a torn prior line before starting ours.
  LARGE_INTEGER size{};
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>((size.QuadPart - 1) & 0xFFFFFFFFu);
    at.OffsetHigh = static_cast<DWORD>((size.QuadPart - 1) >> 32);
    char last = '\0';
    DWORD read = 0;
    // A failed read of that last byte must not be treated the same as
    // one that succeeded and found a newline already there: either way
    // this used to silently skip the heal below, risking exactly the
    // merge it exists to prevent, just never having noticed the read
    // itself had failed.
    if (!ReadFile(file, &last, 1, &read, &at) || read != 1) {
      CloseHandle(file);
      throw std::runtime_error("Cannot append task log");
    }
    if (last != '\n') {
      DWORD wroteNewline = 0;
      // A failed heal here must not be treated as success: it would
      // leave this append's own lines merged onto the torn fragment
      // instead of starting their own, the very thing this guard exists
      // to prevent.
      if (!WriteFile(file, "\n", 1, &wroteNewline, nullptr) ||
          wroteNewline != 1) {
        CloseHandle(file);
        throw std::runtime_error("Cannot append task log");
      }
    }
  }
  DWORD written = 0;
  bool ok = data.size() <= MAXDWORD &&
            WriteFile(file, data.data(), static_cast<DWORD>(data.size()),
                      &written, nullptr) &&
            written == data.size();
  if (!CloseHandle(file) || !ok)
    throw std::runtime_error("Cannot append task log");
#else
  // O_RDWR, not O_WRONLY: the newline guard below reads the file's last
  // byte back (pread fails with EBADF on a write-only descriptor).
  int fd = open(path.c_str(),
               O_RDWR | (create ? O_CREAT : 0) | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0)
    throw std::runtime_error("Cannot open task log");
  // A prior append that died mid-write can leave the file not ending in a
  // newline. Close that line off first, so this new one never merges with
  // a torn fragment instead of starting its own.
  struct stat info{};
  if (fstat(fd, &info) == 0 && info.st_size > 0) {
    char last = '\0';
    ssize_t got;
    do {
      got = pread(fd, &last, 1, info.st_size - 1);
    } while (got < 0 && errno == EINTR);
    // A failed read of that last byte must not be treated the same as
    // one that succeeded and found a newline already there: either way
    // this used to silently skip the heal below, risking exactly the
    // merge it exists to prevent, just never having noticed the read
    // itself had failed.
    if (got != 1) {
      close(fd);
      throw std::runtime_error("Cannot append task log");
    }
    if (last != '\n') {
      ssize_t n;
      do {
        n = write(fd, "\n", 1);
      } while (n != 1 && errno == EINTR);
      // A failed heal here must not be treated as success: it would
      // leave this append's own lines merged onto the torn fragment
      // instead of starting their own, the very thing this guard exists
      // to prevent.
      if (n != 1) {
        close(fd);
        throw std::runtime_error("Cannot append task log");
      }
    }
  }
  size_t pos = 0;
  while (pos < data.size()) {
    auto n = write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    pos += n;
  }
  bool ok = pos == data.size();
  if (close(fd) != 0 || !ok)
    throw std::runtime_error("Cannot append task log");
#endif
}

void appendDiagnostic(const std::filesystem::path &path, std::string_view line) {
  constexpr int cap = 16 * 1024;
  if (line.empty() || line.size() >= cap)
    return;
  // Unlike appendStore, don't create a missing parent: the store may have
  // been removed. Keep the size check and write under the same file lock.
#ifdef _WIN32
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
    return;
  SECURITY_ATTRIBUTES attrs{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, &attrs,
                            OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  LocalFree(descriptor);
  if (file == INVALID_HANDLE_VALUE)
    return;
  BY_HANDLE_FILE_INFORMATION info{};
  OVERLAPPED at{};
  if (GetFileType(file) == FILE_TYPE_DISK &&
      GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 1 &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
      LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                 0, MAXDWORD, MAXDWORD, &at)) {
    LARGE_INTEGER size{}, zero{};
    if (GetFileSizeEx(file, &size)) {
      const bool fits = size.QuadPart <= cap - static_cast<LONGLONG>(line.size());
      if (SetFilePointerEx(file, zero, nullptr, fits ? FILE_END : FILE_BEGIN) &&
          (fits || SetEndOfFile(file))) {
        DWORD written;
        WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
      }
    }
    UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &at);
  }
  CloseHandle(file);
#else
  int fd = open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW |
                                 O_NONBLOCK | O_CLOEXEC, 0600);
  if (fd < 0)
    return;
  struct stat info{};
  // O_NONBLOCK avoids hanging on a FIFO; LOCK_NB avoids waiting on another
  // writer while a failed turn still owes its reply.
  if (flock(fd, LOCK_EX | LOCK_NB) == 0 && fstat(fd, &info) == 0 &&
      S_ISREG(info.st_mode) && info.st_nlink == 1 && info.st_uid == geteuid() &&
      ((info.st_mode & 0777) == 0600 || fchmod(fd, 0600) == 0) &&
      (info.st_size <= cap - static_cast<off_t>(line.size()) || ftruncate(fd, 0) == 0)) {
    while (!line.empty()) {
      const auto n = write(fd, line.data(), line.size());
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        break;
      line.remove_prefix(n);
    }
  }
  close(fd); // unlocks after the last write
#endif
}

bool withFileLock(const std::filesystem::path &directory,
                  const std::function<void()> &critical, bool waits) {
  // The first save may run out of space before there is a file to write.
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error == std::errc::no_space_on_device)
    throw NoSpace();
  if (error)
    throw std::filesystem::filesystem_error("Cannot create store directory", directory, error);
  auto path = directory / "lock";
#ifdef _WIN32
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    if (diskFull(GetLastError()))
      throw NoSpace();
    throw std::runtime_error("Cannot lock preferences");
  }
  OVERLAPPED ov{};
  if (!LockFileEx(file,
                  LOCKFILE_EXCLUSIVE_LOCK | (waits ? 0 : LOCKFILE_FAIL_IMMEDIATELY),
                  0, MAXDWORD, MAXDWORD, &ov)) {
    const bool taken = GetLastError() == ERROR_LOCK_VIOLATION;
    CloseHandle(file);
    if (!waits && taken)
      return false;
    throw std::runtime_error("Cannot lock preferences");
  }
  try {
    critical();
  } catch (...) {
    UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &ov);
    CloseHandle(file);
    throw;
  }
  UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &ov);
  CloseHandle(file);
#else
  int fd =
      open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0 && errno == ENOSPC)
    throw NoSpace();
  if (fd < 0 || flock(fd, waits ? LOCK_EX : LOCK_EX | LOCK_NB) != 0) {
    const bool taken = fd >= 0 && errno == EWOULDBLOCK;
    if (fd >= 0)
      close(fd);
    if (!waits && taken)
      return false;
    throw std::runtime_error("Cannot lock preferences");
  }
  try {
    critical();
  } catch (...) {
    flock(fd, LOCK_UN);
    close(fd);
    throw;
  }
  flock(fd, LOCK_UN);
  close(fd);
#endif
  return true;
}

MemoryState memoryState() {
  if (const char *path = std::getenv("SKINK_TEST_MEMORY_STATE")) {
    std::ifstream in(path);
    std::uint64_t available = 0;
    int pressured = 0;
    if (in >> available >> pressured)
      return {available, pressured != 0};
    return {0, false};
  }
#if defined(__APPLE__)
  MemoryState state{0, false};
  // mach_host_self() returns a send right; this runs on every pressure poll.
  mach_port_t host = mach_host_self();
  vm_size_t page_size = 0;
  host_page_size(host, &page_size);
  vm_statistics64_data_t vmstat;
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (host_statistics64(host, HOST_VM_INFO64,
                         reinterpret_cast<host_info64_t>(&vmstat),
                         &count) == KERN_SUCCESS) {
    std::uint64_t freePages = std::uint64_t(vmstat.free_count) +
                              vmstat.inactive_count + vmstat.purgeable_count;
    state.available = freePages * std::uint64_t(page_size);
  }
  int level = 100;
  size_t len = sizeof(level);
  if (sysctlbyname("kern.memorystatus_level", &level, &len, nullptr, 0) == 0)
    state.pressured = level < 25;
  mach_port_deallocate(mach_task_self(), host);
  return state;
#elif defined(__linux__)
  MemoryState state{0, false};
  std::ifstream meminfo("/proc/meminfo");
  std::uint64_t memAvailable = 0, memTotal = 0;
  std::string line;
  while (std::getline(meminfo, line)) {
    std::istringstream row(line);
    std::string key, unit;
    std::uint64_t value;
    if (!(row >> key >> value >> unit))
      continue;
    if (key == "MemAvailable:")
      memAvailable = value * 1024;
    else if (key == "MemTotal:")
      memTotal = value * 1024;
  }
  state.available = memAvailable;
  state.pressured = memTotal > 0 && memAvailable < memTotal / 4;
  return state;
#elif defined(_WIN32)
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof(status);
  MemoryState state{0, false};
  if (GlobalMemoryStatusEx(&status)) {
    state.available = status.ullAvailPhys;
    state.pressured = status.dwMemoryLoad > 75;
  }
  return state;
#else
  return {0, false};
#endif
}

void testGate(const char *envVar) {
  const char *path = std::getenv(envVar);
  if (!path)
    return;
#ifdef _WIN32
  // Not implemented: the project's own test harnesses run POSIX-only (see
  // appendStore's own Windows caveat elsewhere); a FIFO has no Windows
  // equivalent used here. Unset on Windows, so production behavior there
  // is unaffected either way.
#else
  if (FILE *f = fopen(path, "r")) {
    fgetc(f);
    fclose(f);
  }
#endif
}
