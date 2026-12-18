#include "http.h"
#include <curl/curl.h>
#include <memory>
#include <stdexcept>

using namespace std;
namespace {
void require(bool ok) {
  if (!ok)
    throw runtime_error("Invalid or interrupted response");
}
struct Body {
  const LineHandler &line;
  const atomic_bool *stop;
  string data;
  static size_t write(char *bytes, size_t size, size_t count,
                      void *ctx) noexcept {
    auto &b = *static_cast<Body *>(ctx);
    try {
      b.data.append(bytes, size * count);
      require(b.data.size() < 8 * 1024 * 1024);
      if (b.line) {
        size_t end;
        while ((end = b.data.find('\n')) != string::npos) {
          require(!b.stop || !*b.stop);
          b.line(b.data.substr(0, end));
          b.data.erase(0, end + 1);
        }
      }
      return size * count;
    } catch (...) {
      return 0;
    }
  }
};
int progress(void *ctx, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  return *static_cast<const atomic_bool *>(ctx) ? 1 : 0;
}

} // namespace

string postJson(const string &url, const string &auth,
                const nlohmann::json &payload, const atomic_bool *stop,
                const string &socket, const LineHandler &line) {
  require(!stop || !*stop);
  unique_ptr<CURL, decltype(&curl_easy_cleanup)> c(curl_easy_init(),
                                                   curl_easy_cleanup);
  auto h = c.get();
  require(h);
  string body = payload.dump();
  Body b{line, stop, {}};
  unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
      curl_slist_append(nullptr, "Content-Type: application/json"),
      curl_slist_free_all);
  require(bool(headers));
  if (!auth.empty())
    require(
        curl_slist_append(headers.get(), ("Authorization: " + auth).c_str()));
  if (!socket.empty())
    require(curl_easy_setopt(h, CURLOPT_UNIX_SOCKET_PATH, socket.c_str()) ==
            CURLE_OK);
  curl_easy_setopt(h, CURLOPT_URL, url.c_str());
  curl_easy_setopt(h, CURLOPT_PROXY, "");
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_TIMEOUT, stop ? 120L : 3L);
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.c_str());
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, Body::write);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &b);
  if (stop) {
    require(curl_easy_setopt(h, CURLOPT_XFERINFODATA, stop) == CURLE_OK);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, progress);
  }
  auto code = curl_easy_perform(h);
  long status = 0;
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
  require(code == CURLE_OK && status >= 200 && status < 300);
  return b.data;
}
