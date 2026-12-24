#include "agent/check.h"
#include "tools/passage.h"
#include "tools/tool_context.h"
using namespace std;
using json = nlohmann::json;

static void text() {
  string japanese;
  for (int i = 0; i < 2000; i++)
    japanese += "\u8a9e";
  require(passage::sanitize({{"text", japanese}}).has_value());
  require(passage::sanitize({{"text", string(8000, 'a')}}).has_value());
  require(!passage::sanitize({{"text", string(8001, 'a')}}).has_value());
  require(!passage::sanitize({{"text", ""}}).has_value());
  // Skink's own mark for a part it left out, copied by a model: not the page's words.
  require(!passage::sanitize({{"text", "Open daily" + string(excerpt_detail::kGapMarker) + "\nClosed Monday"}}).has_value());
  require(!passage::sanitize({{"text", "Open daily [part of the page left out] Closed Monday"}}).has_value());
  require(!passage::sanitize({{"text", "Open daily" + string(excerpt_detail::kOmittedMarker)}}).has_value());
  require(passage::sanitize({{"text", "part of the page left out"}}).has_value());
  require(!passage::sanitize(json::object()).has_value());
  require(!passage::sanitize({{"text", 1}}).has_value());
  require(!passage::sanitize(json("not an object")).has_value());
}

// site, worked out from url: sign-in details, a port, IPv6, an upper-case
// scheme, and what's confusable enough to drop it (and url) altogether.
static void site() {
  auto creds = passage::sanitize({{"text", "t"}, {"url", "https://user:pw@example.org/seen"}});
  require(creds && *creds == json{{"text", "t"}, {"site", "example.org"}});

  auto port = passage::sanitize({{"text", "t"}, {"url", "https://example.org:8443/seen"}});
  require(port && *port == json{{"text", "t"}, {"site", "example.org"},
                                {"url", "https://example.org:8443/seen"}});

  auto ipv6 = passage::sanitize({{"text", "t"}, {"url", "https://[::1]:8080/seen"}});
  require(ipv6 && *ipv6 == json{{"text", "t"}, {"site", "[::1]"},
                                {"url", "https://[::1]:8080/seen"}});

  auto upper = passage::sanitize({{"text", "t"}, {"url", "HTTPS://example.org/seen"}});
  require(upper && *upper == json{{"text", "t"}, {"site", "example.org"},
                                  {"url", "HTTPS://example.org/seen"}});

  for (string url : {"https://exa\tmple.com/seen", "https://exa\rmple.com/seen",
                     "https://exa\nmple.com/seen", "https://ex%61mple.com/seen",
                     "https://good.example\\@other.example/"}) {
    auto out = passage::sanitize({{"text", "t"}, {"url", url}});
    require(out && *out == json{{"text", "t"}});
  }

  // An "@" in the path, past the authority, is ordinary.
  auto at = passage::sanitize({{"text", "t"}, {"url", "https://good.example/seen@other"}});
  require(at && *at == json{{"text", "t"}, {"site", "good.example"},
                            {"url", "https://good.example/seen@other"}});

  // A stored site is trusted only when there's no "url" key at all.
  auto kept = passage::sanitize({{"text", "t"}, {"site", "example.org"}});
  require(kept && *kept == json{{"text", "t"}, {"site", "example.org"}});
  // A usable url's own host wins over it, matching or not.
  auto wrong = passage::sanitize(
      {{"text", "t"}, {"site", "evil.example"}, {"url", "https://good.example/seen"}});
  require(wrong && *wrong == json{{"text", "t"}, {"site", "good.example"},
                                  {"url", "https://good.example/seen"}});
  // Any other url present rules it out too: a url key means never trust
  // a stored site, even one not http(s) at all or not even a string.
  for (json badUrl : {json("ftp://evil.example/x"), json(7)}) {
    auto out = passage::sanitize({{"text", "t"}, {"site", "bank.example"}, {"url", badUrl}});
    require(out && *out == json{{"text", "t"}});
  }
}

static void url() {
  require(passage::sanitizeUrl("https://example.org/seen") == "https://example.org/seen");
  require(!passage::sanitizeUrl("ftp://example.org/seen"));
  require(!passage::sanitizeUrl("https://example.org/seen?q=1"));
  require(!passage::sanitizeUrl("https://user@example.org/seen"));
  require(!passage::sanitizeUrl("https://example.org/" + string(2100, 'p')));
  require(passage::sanitizeUrl("https://example.org/seen#frag") == "https://example.org/seen");
  require(passage::sanitizeUrl("https://example.org:8443/seen") == "https://example.org:8443/seen");
  require(passage::sanitizeUrl("https://[::1]:8080/seen") == "https://[::1]:8080/seen");
  require(passage::sanitizeUrl("HTTPS://example.org/seen") == "HTTPS://example.org/seen");
  require(!passage::sanitizeUrl("https://exa\tmple.com/seen"));
  require(!passage::sanitizeUrl("https://exa\rmple.com/seen"));
  require(!passage::sanitizeUrl("https://exa\nmple.com/seen"));
  require(!passage::sanitizeUrl("https://ex%61mple.com/seen"));
  require(!passage::sanitizeUrl("https://good.example\\@other.example/"));
  require(passage::sanitizeUrl("https://good.example/seen@other") ==
         "https://good.example/seen@other");
}

int main() {
  text();
  site();
  url();
}
