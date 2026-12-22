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
std::chrono::seconds idleTimeout() {
  if (const char *env = std::getenv("SKINK_TEST_IDLE_SECONDS")) {
    try {
      return std::chrono::seconds(std::stoll(env));
    } catch (...) {
    }
  }
  return std::chrono::minutes(10);
}

// Test-only, and only ever consulted by the background startup load: an
// artificial delay before that load's real work begins, so a test can
// reliably land requests while it's still in flight. Interruptible by
// abandon, the same as the real load's own progress callback below.
std::chrono::seconds testLoadDelay() {
  if (const char *env = std::getenv("SKINK_TEST_LOAD_SECONDS")) {
    try {
      return std::chrono::seconds(std::stoll(env));
    } catch (...) {
    }
  }
  return std::chrono::seconds(0);
}

// Sum every buffer type: fit.h's helper drops CPU extra buffers on CPU-only
// machines. Our builds use one pool (unified or system memory), so none double-count.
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
  // Set before anything else: a load already running (the background
  // startup load, or the real llama_model_load_from_file call its progress
  // callback below can see this flag from) must abort as soon as it can,
  // so stdin EOF mid-load still exits promptly rather than waiting out a
  // whole model load first.
  abandon = true;
  {
    // Under the lock, or the notify can be lost before idleLoop waits.
    std::lock_guard<std::mutex> lock(idleMutex);
    idleStop = true;
  }
  idleWake.notify_all();
  // Join the background loader before the idler and state.reset(): once
  // abandon is set, the loader never touches `state` again (it only
  // publishes a result under `guard`, below, and this flag short-circuits
  // that), so there's nothing left for it to race with here.
  if (loader.joinable())
    loader.join();
  if (idler.joinable())
    idler.join();
  if (state) {
    state.reset();
    llama_backend_free();
  }
}

// Caller holds `guard`. Builds params from scratch and loads the model,
// throwing MemoryRefusal rather than allocating into a machine with too
// little free memory. Never touches `state`, `loading` or `loadError`
// itself, and never holds `guard` for the load itself when called from
// startBackground - only loadLocked's caller (an ordinary synchronous
// (re)load) holds `guard` across this whole call.
std::unique_ptr<Inference::State> Inference::buildState() {
  if (!std::filesystem::is_regular_file(nativePath(modelPath))) {
    if (backgroundLoad)
      throw ModelMissing();
    throw std::runtime_error("Select a local GGUF model");
  }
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
  // A false return aborts load_model promptly, instead of finishing a
  // multi-second load the destructor has already decided to abandon.
  params.load_progress_callback = [](float, void *data) {
    return !static_cast<std::atomic_bool *>(data)->load();
  };
  params.load_progress_callback_user_data = &abandon;
  if (abandon)
    throw std::runtime_error("Abandoned before loading");
  llama_backend_init();
  llama_numa_init(params.numa);

  const std::uint64_t estimate = estimateRequiredBytes(params);
  required = estimate;
  const MemoryState mem = memoryState();
  if (mem.available < estimate)
    throw MemoryRefusal(estimate, mem.available);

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
  return next;
}

void Inference::loadLocked() { publish(buildState()); }

void Inference::publish(std::unique_ptr<State> built) {
  state = std::move(built);
  lastUse = std::chrono::steady_clock::now();
  if (!idler.joinable())
    idler = std::thread([this] { idleLoop(); });
}

bool Inference::waitForLoad(std::unique_lock<std::mutex> &lock,
                           const std::atomic_bool &stop) {
  bool waited = false;
  while (loading) {
    waited = true;
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    lock.lock();
    if (stop.load() && loading)
      throw std::runtime_error("Cancelled while waiting for the model to load");
  }
  return waited;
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
    if (state && !loading &&
        std::chrono::steady_clock::now() - lastUse >= idleTimeout())
      state.reset(); // Free the model; the next complete() reloads it.
  }
}

void Inference::start(const std::string &model) {
  modelPath = model;
  std::lock_guard<std::mutex> lock(guard);
  loadLocked();
}

void Inference::startBackground(const std::string &model,
                                std::function<void(ModelLoadOutcome)> onDone) {
  modelPath = model;
  backgroundLoad = true;
  {
    std::lock_guard<std::mutex> lock(guard);
    loading = true;
  }
  loader = std::thread([this, onDone = std::move(onDone)] {
    const auto deadline = std::chrono::steady_clock::now() + testLoadDelay();
    while (!abandon && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));

    std::unique_ptr<State> built;
    std::exception_ptr failure;
    try {
      built = buildState();
    } catch (...) {
      failure = std::current_exception();
    }

    ModelLoadOutcome outcome;
    {
      std::lock_guard<std::mutex> lock(guard);
      loading = false;
      if (failure) {
        loadError = failure;
        try {
          std::rethrow_exception(failure);
        } catch (const MemoryRefusal &refusal) {
          outcome.memory = true;
          outcome.required = refusal.required;
          outcome.available = refusal.available;
        } catch (const ModelMissing &) {
          outcome.missing = true;
        } catch (...) {
          // Any other failure: outcome stays "neither", the generic
          // load_failed startup reason, with no special in-band reason
          // for a later request either (that falls back to turn_failed).
        }
      } else {
        publish(std::move(built));
        loadError = nullptr;
        outcome.ok = true;
      }
      loadWake.notify_all();
    }
    // abandon means the process is shutting down (stdin EOF): the Session
    // that would receive this callback may already be gone.
    if (!abandon.load() && onDone)
      onDone(outcome);
  });
}

// For background work the client can send again later. Under memory pressure,
// refuse at once: waiting here would keep the user's next message out.
void Inference::prepare(const std::atomic_bool &stop) {
  std::unique_lock<std::mutex> lock(guard);
  if (const MemoryState mem = memoryState(); mem.pressured)
    throw MemoryRefusal(required.load(), mem.available);
  bool waited = waitForLoad(lock, stop);
  if (!state) {
    if (waited)
      std::rethrow_exception(loadError);
    loadLocked();
  }
  lastUse = std::chrono::steady_clock::now();
}

void Inference::complete(const std::string &body, const std::atomic_bool &stop,
                         const LineHandler &line) {
  std::unique_lock<std::mutex> lock(guard);
  struct TouchOnExit {
    Inference &self;
    ~TouchOnExit() { self.lastUse = std::chrono::steady_clock::now(); }
  } touch{*this};
  bool waited = waitForLoad(lock, stop);
  if (!state) {
    if (waited)
      // This call waited for someone else's load (the background startup
      // load), which ended in failure: report that failure in-band, the
      // same shape a load this call started itself would have thrown,
      // without starting a second one for it.
      std::rethrow_exception(loadError);
    loadLocked(); // Idle-unloaded since the last turn; re-check and reload.
  }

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
