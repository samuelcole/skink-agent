#include "agent/session.h"
#include "platform/platform.h"
#include <curl/curl.h>
#include <iostream>
using namespace std;
#ifdef _WIN32
int wmain(int argc, wchar_t **wide) {
  vector<string> argv;
  for (int i = 0; i < argc; ++i) {
    auto utf8 = filesystem::path(wide[i]).u8string();
    argv.emplace_back(utf8.begin(), utf8.end());
  }
#else
int main(int argc, char **argv) {
#endif
  initializePlatform();
  if (argc == 2 && string(argv[1]) == "--version") {
    cout << "skink-agent 0.2.0" << endl;
    return 0;
  }
  if (argc != 4 || (string(argv[1]) != "acp" && string(argv[1]) != "gecko")) {
    cerr << "Usage: skink-agent acp MODEL.gguf|--codex|--gateway|--setup STORE"
         << endl;
    return 2;
  }
  if (curl_global_init(CURL_GLOBAL_DEFAULT))
    return 1;
  const bool gecko = string(argv[1]) == "gecko";
  try {
    Session session;
    session.start(argv[2], argv[3], gecko);
  } catch (const MemoryRefusal &refusal) {
    if (gecko) {
      cout << "skink-agent memory " << refusal.required << " "
           << refusal.available << endl;
    } else {
      cerr << "Not enough free memory to load this model: needs about "
           << (refusal.required / (1024.0 * 1024 * 1024)) << " GB, "
           << (refusal.available / (1024.0 * 1024 * 1024))
           << " GB free" << endl;
    }
    return 3;
  } catch (const StoreInUse &) {
    if (gecko)
      cout << "skink-agent in use" << endl;
    else
      cerr << "Another skink-agent is using this store" << endl;
    return 4;
  } catch (const std::exception &) {
    cerr << "Skink agent startup failed" << endl;
    return 1;
  }
  curl_global_cleanup();
}
