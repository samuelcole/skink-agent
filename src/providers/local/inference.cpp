#include "inference.h"
#include "arg.h"
#include "fit.h"
#include "platform/platform.h"
#include "server-context.h"
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <stdexcept>

namespace {
// 1 GiB of headroom above the estimate, so the model never pushes the
// machine into swap even when the estimate is slightly optimistic.
constexpr std::uint64_t kHeadroom = std::uint64_t(1) << 30;

std::chrono::seconds idleTimeout() {
  if (const char *env = std::getenv("SKINK_TEST_IDLE_SECONDS")) {
    try {
      return std::chrono::seconds(std::stoll(env));
    } catch (...) {
    }
  }
  return std::chrono::minutes(10);
}

// Load + context with no_alloc, summed per the fit header's own per-buft
// accounting: each buffer type is attributed to exactly one entry (a device
// or the trailing host entry), never both, so summing every entry's
// model+context+compute bytes double-counts nothing. On Apple's unified
// memory the Metal "device" entry and the host entry draw from the same
// physical pool, but since we never add their separate .free/.total fields
// here (only our own memoryState() reading for "available"), that unified
// pool is also never counted twice.
std::uint64_t estimateRequiredBytes(common_params &params) {
  auto mparams = common_model_params_to_llama(params);
  auto cparams = common_context_params_to_llama(params);
  std::vector<ggml_backend_dev_t> devs;
  uint32_t hpNgl = 0, hpNCtxTrain = 0, hpNExpert = 0;
  auto breakdown = common_get_device_memory_data(
      params.model.path.c_str(), &mparams, &cparams, devs, hpNgl,
      hpNCtxTrain, hpNExpert, GGML_LOG_LEVEL_ERROR);
  std::uint64_t required = 0;
  for (auto &entry : breakdown)
    required += entry.model + entry.context + entry.compute;
  return required;
}
} // namespace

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
  idleStop = true;
  idleWake.notify_all();
  if (idler.joinable())
    idler.join();
  if (state) {
    state.reset();
    llama_backend_free();
  }
}

// Caller holds `guard`. Builds params from scratch and loads the model,
// throwing MemoryRefusal rather than allocating into a machine with too
// little free memory.
void Inference::loadLocked() {
  if (!std::filesystem::is_regular_file(nativePath(modelPath)))
    throw std::runtime_error("Select a local GGUF model");
  std::vector<std::string> args = {"skink-agent",
                                   "--no-ui",
                                   "--offline",
                                   "-m",
                                   modelPath,
                                   "-a",
                                   "local",
                                   "-np",
                                   "1",
                                   "-c",
                                   "32768",
                                   "--reasoning",
                                   "off",
                                   "--reasoning-budget",
                                   "0",
                                   "--temp",
                                   "0",
                                   "--seed",
                                   "42",
                                   "--no-context-shift"};
  std::vector<char *> words;
  for (auto &arg : args)
    words.push_back(arg.data());
  words.push_back(nullptr);
  common_init();
  auto next = std::make_unique<State>();
  auto &params = next->params;
  if (!common_params_parse(static_cast<int>(args.size()), words.data(), params,
                           LLAMA_EXAMPLE_SERVER))
    throw std::runtime_error("Invalid model parameters");
  llama_backend_init();
  llama_numa_init(params.numa);

  const std::uint64_t required = estimateRequiredBytes(params);
  const MemoryState mem = memoryState();
  if (mem.available < required + kHeadroom)
    throw MemoryRefusal(required, mem.available);

  next->routes = std::make_unique<server_routes>(params, next->context);
  if (!next->context.load_model(params))
    throw std::runtime_error("Local model failed to load");
  next->routes->update_meta(next->context);
  next->worker = std::thread([ctx = &next->context] { ctx->start_loop(); });

  // start_loop sets running=true on entry. Wait for an actual queue round trip
  // so immediate stdin EOF cannot terminate the queue before it starts.
  auto reader = next->context.get_response_reader();
  server_task probe(SERVER_TASK_TYPE_SLOT_GET);
  probe.id = reader.get_new_id();
  reader.post_task(std::move(probe));
  auto result = reader.next([] { return false; });
  if (!result || result->is_error())
    throw std::runtime_error("Local inference queue failed to start");
  state = std::move(next);
}

void Inference::idleLoop() {
  while (true) {
    std::unique_lock<std::mutex> wait(idleMutex);
    idleWake.wait_for(wait, std::chrono::milliseconds(500),
                      [this] { return idleStop.load(); });
    if (idleStop)
      return;
    wait.unlock();
    std::lock_guard<std::mutex> lock(guard);
    if (state &&
        std::chrono::steady_clock::now() - lastUse >= idleTimeout())
      state.reset(); // Free the model; the next complete() reloads it.
  }
}

void Inference::start(const std::string &model) {
  modelPath = model;
  std::lock_guard<std::mutex> lock(guard);
  loadLocked();
  lastUse = std::chrono::steady_clock::now();
  idler = std::thread([this] { idleLoop(); });
}

void Inference::complete(const std::string &body, const std::atomic_bool &stop,
                         const LineHandler &line) {
  std::lock_guard<std::mutex> lock(guard);
  struct TouchOnExit {
    Inference &self;
    ~TouchOnExit() { self.lastUse = std::chrono::steady_clock::now(); }
  } touch{*this};
  if (!state)
    loadLocked(); // Idle-unloaded since the last turn; re-check and reload.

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
