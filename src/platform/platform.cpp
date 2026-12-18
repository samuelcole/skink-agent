#include "platform/platform.h"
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

std::filesystem::path nativePath(std::string_view utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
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
