#include "platform/platform.h"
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

std::filesystem::path nativePath(std::string_view utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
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
void lockStore(const std::filesystem::path &directory) {
  std::filesystem::create_directories(directory);
  auto path = directory / "chats.json.lock";
#ifdef _WIN32
  if (CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                  nullptr) == INVALID_HANDLE_VALUE)
    throw std::runtime_error("Cannot secure or lock chat store");
#else
  int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0)
    throw std::runtime_error("Cannot lock chat store");
#endif
}

// A stale temporary file can remain after a forced exit. Never follow it or
// rely on its permissions, even when the caller supplied an existing directory.
void saveStore(const std::filesystem::path &path, const std::string &data) {
  auto tmp = path;
  tmp += ".tmp";
  std::filesystem::remove(tmp);
#ifdef _WIN32
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
    throw std::runtime_error("Cannot create store permissions");
  SECURITY_ATTRIBUTES attrs{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &attrs, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  LocalFree(descriptor);
  if (file == INVALID_HANDLE_VALUE)
    throw std::runtime_error("Cannot create chat file");
  DWORD written = 0;
  bool ok = data.size() <= MAXDWORD &&
            WriteFile(file, data.data(), static_cast<DWORD>(data.size()),
                      &written, nullptr) &&
            written == data.size();
  if (!CloseHandle(file) || !ok)
    throw std::runtime_error("Cannot save chat");
#else
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0)
    throw std::runtime_error("Cannot create chat file");
  size_t pos = 0;
  while (pos < data.size()) {
    auto n = write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    pos += n;
  }
  if (close(fd) != 0 || pos != data.size())
    throw std::runtime_error("Cannot save chat");
#endif
  std::filesystem::rename(tmp, path);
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
