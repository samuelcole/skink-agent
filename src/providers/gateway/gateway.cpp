#include "net/http.h"
#include "providers/completion.h"
#include "providers/provider.h"
#include <algorithm>
#include <cstdlib>
#include <hash/hash.h>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <thread>
using namespace std;
using namespace agent_cpp;
using json = nlohmann::json;
static void require(bool ok) {
  if (!ok)
    throw runtime_error("Invalid or interrupted response");
}
// Otari's API moved from otari.ai, which now answers 404, to api.otari.ai. The
// address in the configuration stays the server's identity, because chats are
// filed under it. Only the requests move.
string gatewayRequestApi(const string &api) {
  return api == "https://otari.ai/api/v1" || api == "https://otari.ai/v1"
             ? "https://api.otari.ai/api/v1"
             : api;
}
static bool officialOtari(const string &api) {
  if (api == "https://api.otari.ai/api/v1" || api == "https://eu.api.otari.ai/api/v1")
    return true;
  // The packaged headless harness uses the same loopback-only exception as
  // the browser. Never let a remote custom service attest these facts.
  const auto *fixture = getenv("SKINK_TEST_OTARI");
  if (!fixture || !api.starts_with("http://127.0.0.1:"))
    return false;
  const string expected(fixture);
  return api == expected + "/v1" || api == expected + "/api/v1";
}
// How often one step is asked, and the seconds that are worth waiting between.
constexpr int kTries = 5;
constexpr long kLongestWait = 60;
class Gateway final : public Provider {
  const string api, model, key;
  atomic_bool omitTemperature{false};

public:
  Gateway(const string &root, const atomic_bool &stop, const string &endpoint,
          const string &model, const string &key, const string &identity)
      : Provider("gateway-" + identity, "Gateway",
                 root + "/gateways/" + identity, stop),
        api(gatewayRequestApi(endpoint)), model(model), key(key) {}
  string start() override { return model; }
  bool sameKey(const Provider &other) const override {
    const auto *gateway = dynamic_cast<const Gateway *>(&other);
    return gateway && gateway->key == key;
  }
  common_chat_msg generate(const Generation &step) override try {
    const auto &stop = step.stop ? *step.stop : stopped;
    // Several tasks at once can be more than the server takes. It says so
    // before the first word, so asking again repeats nothing.
    for (int tries = 1;; ++tries)
      try {
        require(!*left);
        return chatCompletion(step, stop, api + "/chat/completions", model, key,
                              nullptr, false, &omitTemperature, left.get(),
                              officialOtari(api));
      } catch (const Refused &refused) {
        const long wait =
            refused.retryAfter ? refused.retryAfter : 1L << (tries - 1);
        if (refused.reason != Refused::Reason::limit || !step.held ||
            tries == kTries || wait > kLongestWait)
          throw;
        (*step.held)(true);
        const auto until =
            chrono::steady_clock::now() + chrono::seconds(wait);
        while (!stop && !*left && chrono::steady_clock::now() < until)
          this_thread::sleep_for(chrono::milliseconds(20));
        require(!stop);
        (*step.held)(false);
      }
  } catch (...) {
    if (*left)
      throw SignedOut();
    throw;
  }
};

// Only the launching application writes this line, before readiness and ACP.
// Never accept a destination or a credential from a chat or a page tool.
unique_ptr<Provider> gateway(const string &root, const atomic_bool &stop) {
  string line;
  require(bool(getline(cin, line)) && line.size() <= 16384);
  return configuredGateway(root, stop, json::parse(line));
}

unique_ptr<Provider> configuredGateway(const string &root,
                                       const atomic_bool &stop,
                                       const json &config) {
  require(config.dump().size() <= 16384);
  const string api = config.at("api"), model = config.at("model"),
               key = config.at("key");
  static const regex endpoint(
      R"(^(https://[A-Za-z0-9.-]+|https?://(127\.0\.0\.1|localhost|\[::1\]))(:[0-9]{1,5})?(/[a-zA-Z0-9_-]+)*$)");
  require(api.size() <= 512 && regex_match(api, endpoint));
  require(!model.empty() && model.size() <= 256 &&
          model.find(key) == string::npos &&
          all_of(model.begin(), model.end(),
                 [](unsigned char c) { return c >= 33 && c <= 126; }));
  require(!key.empty() && all_of(key.begin(), key.end(), [](unsigned char c) {
    return c >= 33 && c <= 126;
  }));
  const string account = config.value("account", "");
  require(account.size() <= 128 && account.find(key) == string::npos &&
          all_of(account.begin(), account.end(),
                 [](unsigned char c) { return c >= 33 && c <= 126; }));
  auto made = make_unique<Gateway>(root, stop, api, model, key,
                                   hash_sha256_hex(api.data(), api.size()));
  made->account = account;
  if (config.contains("provider") && config.at("provider").is_string())
    made->company = config.at("provider");
  return made;
}
