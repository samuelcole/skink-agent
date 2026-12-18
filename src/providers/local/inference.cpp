#include "inference.h"
#include "arg.h"
#include "platform/platform.h"
#include "server-context.h"
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <thread>

struct Inference::State {
  common_params params;
  server_context context;
  std::unique_ptr<server_routes> routes;
  std::thread worker;

  ~State() {
    if (worker.joinable()) {
      context.terminate();
      worker.join();
    }
  }
};

Inference::Inference() = default;
Inference::~Inference() {
  if (state) {
    state.reset();
    llama_backend_free();
  }
}

void Inference::start(const std::string &model) {
  if (!std::filesystem::is_regular_file(nativePath(model)))
    throw std::runtime_error("Select a local GGUF model");
  std::vector<std::string> args = {"skink-agent", "--no-ui",
                                   "--offline",   "-m",
                                   model,         "-a",
                                   "local",       "-np",
                                   "1",           "-c",
                                   "32768",       "--reasoning",
                                   "off",         "--reasoning-budget",
                                   "0",           "--temp",
                                   "0",           "--seed",
                                   "42",          "--no-context-shift"};
  std::vector<char *> words;
  for (auto &arg : args)
    words.push_back(arg.data());
  words.push_back(nullptr);
  common_init();
  state = std::make_unique<State>();
  auto &params = state->params;
  if (!common_params_parse(static_cast<int>(args.size()), words.data(), params,
                           LLAMA_EXAMPLE_SERVER))
    throw std::runtime_error("Invalid model parameters");
  llama_backend_init();
  llama_numa_init(params.numa);
  state->routes = std::make_unique<server_routes>(params, state->context);
  if (!state->context.load_model(params))
    throw std::runtime_error("Local model failed to load");
  state->routes->update_meta(state->context);
  state->worker = std::thread([ctx = &state->context] { ctx->start_loop(); });

  // start_loop sets running=true on entry. Wait for an actual queue round trip
  // so immediate stdin EOF cannot terminate the queue before it starts.
  auto reader = state->context.get_response_reader();
  server_task probe(SERVER_TASK_TYPE_SLOT_GET);
  probe.id = reader.get_new_id();
  reader.post_task(std::move(probe));
  auto result = reader.next([] { return false; });
  if (!result || result->is_error())
    throw std::runtime_error("Local inference queue failed to start");
}

void Inference::complete(const std::string &body, const std::atomic_bool &stop,
                         const LineHandler &line) {
  // Reuse llama.cpp's chat templates and streaming codec without binding HTTP.
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(120);
  const std::function<bool()> interrupted = [&] {
    return stop.load() || std::chrono::steady_clock::now() >= deadline;
  };
  server_http_req request{{}, {},         "/v1/chat/completions", {}, body,
                          {}, interrupted};
  auto response = state->routes->post_chat_completions(request);
  if (!response || response->status != 200 || !response->is_stream())
    throw std::runtime_error("Local generation failed");
  size_t total = 0;
  bool more = true;
  while (more && !interrupted()) {
    std::string chunk;
    more = response->next(chunk);
    total += chunk.size();
    if (total >= 8 * 1024 * 1024)
      throw std::runtime_error("Local response too large");
    std::istringstream lines(chunk);
    for (std::string part; std::getline(lines, part);)
      line(std::move(part));
  }
  response->on_complete();
}
