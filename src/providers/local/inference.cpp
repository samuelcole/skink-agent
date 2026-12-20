#include "inference.h"
#include "arg.h"
#include "llama-ext.h"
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

// common/fit.h's common_get_device_memory_data only keeps a non-host buffer
// type if ggml_backend_buft_get_device(buft) is one of the model's own
// devices. A CPU-only build's "extra" buffer types (repack/AMX/KleidiAI;
// ggml-cpu/repack.cpp leaves is_host unset) report the CPU device, which
// isn't among a model's devices on a CPU-only machine, so their weights
// silently drop out of that count. Do the no-alloc load ourselves instead,
// and sum every buffer type llama_get_memory_breakdown reports, regardless
// of device. This build only ever runs against one pool of memory at a
// time (Apple's unified memory, or plain system memory on CPU), so every
// buffer type we see here draws from the same pool and none of this needs
// attributing to a device at all.
std::uint64_t estimateRequiredBytes(common_params &params) {
  auto mparams = common_model_params_to_llama(params);
  const auto cparams = common_context_params_to_llama(params);
  mparams.no_alloc = true;
  mparams.load_mode = LLAMA_LOAD_MODE_NONE;

  struct ModelGuard {
    llama_model *model = nullptr;
    ~ModelGuard() {
      if (model)
        llama_model_free(model);
    }
  } modelGuard;
  modelGuard.model =
      llama_model_load_from_file(params.model.path.c_str(), mparams);
  if (!modelGuard.model)
    throw std::runtime_error("Local model failed to load");

  struct ContextGuard {
    llama_context *ctx = nullptr;
    ~ContextGuard() {
      if (ctx)
        llama_free(ctx);
    }
  } contextGuard;
  contextGuard.ctx = llama_init_from_model(modelGuard.model, cparams);
  if (!contextGuard.ctx)
    throw std::runtime_error("Local model failed to load");

  std::uint64_t required = 0;
  for (const auto &[buft, mb] : llama_get_memory_breakdown(contextGuard.ctx))
    required += mb.model + mb.context + mb.compute;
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
  {
    // Set under the same lock idleLoop's wait_for uses, or the notify can
    // land between idleLoop's predicate check and its wait, a lost wakeup
    // that only self-corrects after wait_for's own 500 ms timeout.
    std::lock_guard<std::mutex> lock(idleMutex);
    idleStop = true;
  }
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
