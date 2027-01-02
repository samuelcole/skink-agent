#include "net/http.h"
#include <chrono>
#include <curl/curl.h>
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string_view>

using namespace std;
namespace {
void require(bool ok) {
  if (!ok)
    throw runtime_error("Invalid or interrupted response");
}
constexpr long streamIdleSeconds = 120;
struct Body {
  CURL *handle;
  const LineHandler &line;
  const atomic_bool *stop, *left;
  bool readBadRequest;
  bool watchIdle;
  string data;
  chrono::steady_clock::time_point lastData = chrono::steady_clock::now();
  size_t received = 0;
  bool sawCode = false;
  long otariStatus = 0;
  bool readOtari = false, headersEnded = false;
  bool sawProvider = false, sawHosted = false, sawCount = false, sawFallback = false;
  bool one = false, direct = false;
  OtariResponse otari;
  static size_t header(char *bytes, size_t size, size_t count,
                       void *ctx) noexcept {
    auto &b = *static_cast<Body *>(ctx);
    const string_view line(bytes, size * count);
    const auto named = [&](string_view field) {
      return line.size() >= field.size() &&
             curl_strnequal(bytes, field.data(), field.size());
    };
    const auto value = [&] {
      auto text = line.substr(line.find(':') + 1);
      while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
      while (!text.empty() && string_view(" \t\r\n").find(text.back()) != string_view::npos)
        text.remove_suffix(1);
      return text;
    };
    if (line.starts_with("HTTP/")) { // discard any interim response
      b.sawCode = b.headersEnded = false;
      b.otariStatus = 0;
      b.sawProvider = b.sawHosted = b.sawCount = b.sawFallback = false;
      b.one = b.direct = false;
      b.otari = {};
    } else if (line == "\r\n" || line == "\n") {
      b.headersEnded = true;
    } else if (!b.headersEnded) {
      if (named("Otari-Error-Code:")) {
        const auto v = value();
        b.otariStatus = b.sawCode ? 0 : v == "insufficient_funds" ? 402
                          : v == "context_length_exceeded" ? 400 : 0;
        b.sawCode = true;
      } else if (b.readOtari && named("Otari-Provider:")) {
        const auto v = value();
        if (!b.sawProvider && !v.empty() && v.size() <= 64 &&
            v.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") == string_view::npos) {
          try { b.otari.provider = v; } catch (...) { b.otari.provider.clear(); }
        } else {
          b.otari.provider.clear();
        }
        b.sawProvider = true;
      } else if (b.readOtari && named("Otari-Deployment-Paid:")) {
        const auto v = value();
        using Hosted = OtariResponse::Hosted;
        b.otari.hosted = b.sawHosted ? Hosted::unknown : v == "true" ? Hosted::yes
                                                   : v == "false" ? Hosted::no : Hosted::unknown;
        b.sawHosted = true;
      } else if (b.readOtari && named("Otari-Attempt-Count:")) {
        b.one = !b.sawCount && value() == "1";
        b.sawCount = true;
      } else if (b.readOtari && named("Otari-Fallback:")) {
        b.direct = !b.sawFallback && value() == "false";
        b.sawFallback = true;
      }
    }
    return size * count;
  }
  static size_t write(char *bytes, size_t size, size_t count,
                      void *ctx) noexcept {
    auto &b = *static_cast<Body *>(ctx);
    try {
      long status = 0;
      if (curl_easy_getinfo(b.handle, CURLINFO_RESPONSE_CODE, &status) !=
          CURLE_OK)
        return 0;
      if ((status == 400 && b.readBadRequest) ||
          (status == 402 && b.otariStatus == 402)) {
        require(b.data.size() + size * count <= 4096);
        b.data.append(bytes, size * count);
        return size * count;
      }
      if (status < 200 || status >= 300)
        return 0;
      if (b.watchIdle && size && count)
        b.lastData = chrono::steady_clock::now();
      b.received += size * count;
      require(b.received < 8 * 1024 * 1024);
      b.data.append(bytes, size * count);
      if (b.line) {
        size_t end;
        while ((end = b.data.find('\n')) != string::npos) {
          require((!b.stop || !*b.stop) && (!b.left || !*b.left));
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
// Called once there's a connection, just before the request goes out.
struct Sending {
  const atomic_bool *stop, *left;
  bool started = false;
};
int beforeSending(void *ctx, char *, char *, int, int) {
  auto &sending = *static_cast<Sending *>(ctx);
  if ((sending.stop && *sending.stop) || (sending.left && *sending.left))
    return CURL_PREREQFUNC_ABORT;
  sending.started = true;
  return CURL_PREREQFUNC_OK;
}
int progress(void *ctx, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  const auto &b = *static_cast<const Body *>(ctx);
  if (*b.stop || (b.left && *b.left))
    return 1;
  return b.watchIdle && chrono::steady_clock::now() - b.lastData >=
                            chrono::seconds(streamIdleSeconds);
}

} // namespace

string postJson(const string &url, const string &auth,
                const nlohmann::json &payload, const atomic_bool *stop,
                const LineHandler &line, const HttpOptions &options) {
  if ((stop && *stop) || (options.left && *options.left))
    throw NotSent();
  unique_ptr<CURL, decltype(&curl_easy_cleanup)> c(curl_easy_init(),
                                                   curl_easy_cleanup);
  auto h = c.get();
  require(h);
  string body = payload.dump();
  // Explicit deadlines (including memory work) always bound the whole call.
  Body b{h, line, stop, options.left, options.refusal != nullptr,
         stop && line && !options.timeoutSeconds, {}};
  unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
      curl_slist_append(nullptr, "Content-Type: application/json"),
      curl_slist_free_all);
  require(bool(headers));
  if (!auth.empty())
    require(
        curl_slist_append(headers.get(), ("Authorization: " + auth).c_str()));
  for (const auto &header : options.headers)
    require(curl_slist_append(headers.get(), header.c_str()));
  curl_easy_setopt(h, CURLOPT_URL, url.c_str());
  curl_easy_setopt(h, CURLOPT_PROXY, "");
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  if (b.watchIdle)
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, streamIdleSeconds);
  else
    curl_easy_setopt(h, CURLOPT_TIMEOUT,
                     options.timeoutSeconds ? options.timeoutSeconds
                     : stop                 ? 120L
                                            : 3L);
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.c_str());
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, Body::write);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &b);
  b.readOtari = options.otari != nullptr;
  if (options.refusal || b.readOtari) {
    require(curl_easy_setopt(h, CURLOPT_HEADERDATA, &b) == CURLE_OK &&
            curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, Body::header) == CURLE_OK);
  }
  if (stop) {
    require(curl_easy_setopt(h, CURLOPT_XFERINFODATA, &b) == CURLE_OK);
    require(curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L) == CURLE_OK);
    require(curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, progress) == CURLE_OK);
  }
  Sending sending{stop, options.left};
  // Without it nobody could tell what was sent, so nothing is.
  require(curl_easy_setopt(h, CURLOPT_PREREQDATA, &sending) == CURLE_OK &&
          curl_easy_setopt(h, CURLOPT_PREREQFUNCTION, beforeSending) ==
              CURLE_OK);
  auto code = curl_easy_perform(h);
  long status = 0, out = 0;
  curl_easy_getinfo(h, CURLINFO_REQUEST_SIZE, &out);
  // Only if everything agrees: called unsent by mistake, a click is done twice.
  if (code != CURLE_OK && !sending.started && out == 0)
    throw NotSent();
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
  if (options.refusal && code == CURLE_OK &&
      (status == 400 || (status == 402 && b.otariStatus == status)))
    *options.refusal = std::move(b.data);
  if (status && (status < 200 || status >= 300)) {
    curl_off_t wait = 0; // Retry-After, given in seconds or as a date
    if (curl_easy_getinfo(h, CURLINFO_RETRY_AFTER, &wait) != CURLE_OK)
      wait = 0;
    throw HttpStatus(status, b.otariStatus == status,
                     static_cast<long>(min<curl_off_t>(wait, 86400)));
  }
  require(code == CURLE_OK && status);
  if (options.otari) {
    if (b.otari.provider.empty())
      b.otari.hosted = OtariResponse::Hosted::unknown;
    b.otari.singleAttempt = b.one && b.direct;
    *options.otari = std::move(b.otari);
  }
  return b.data;
}
