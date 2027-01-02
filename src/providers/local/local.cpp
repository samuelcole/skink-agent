#include "inference.h"
#include "platform/platform.h"
#include "providers/completion.h"
#include "providers/provider.h"
#include <chrono>
#include <stdexcept>
#include <thread>
using namespace std;
namespace {
using namespace std::chrono;
// The memory-service session samples the model in the background. While the
// machine is under memory pressure, hold off rather than compete with
// whatever the user is doing. Interactive chat turns never wait here.
void waitWhilePressured(const atomic_bool &stopped,
                        steady_clock::time_point deadline) {
  while (memoryState().pressured) {
    if (stopped.load())
      throw runtime_error("Stopped while waiting for memory pressure to clear");
    if (steady_clock::now() >= deadline)
      throw runtime_error(
          "Timed out waiting for memory pressure to clear");
    for (int step = 0;
        step < 20 && !stopped.load() && steady_clock::now() < deadline;
        ++step)
      this_thread::sleep_for(milliseconds(100));
  }
}
} // namespace
class Local final : public Provider {
  Inference worker;
  const string file;

public:
  Local(const string &file, const string &root, const atomic_bool &stop)
      : Provider("native", "Local GGUF", root, stop), file(file) {}
  string localModel() const override {
    auto name = utf8Path(nativePath(file).stem()).substr(0, 256);
    for (auto &c : name)
      if (c < 33 || c > 126)
        c = '-';
    return name.empty() ? "unknown" : name;
  }
  string start() override {
    worker.start(file);
    return "local";
  }
  void startBackground(std::function<void(ModelLoadOutcome)> onDone) override {
    worker.startBackground(file, std::move(onDone));
  }
  void prepare(const atomic_bool &stop) override { worker.prepare(stop); }
  common_chat_msg generate(const Generation &step) override {
    const auto &stop = step.stop ? *step.stop : stopped;
    // Background work also lets a chat go first, and then starts over.
    const bool background =
        step.session == "memory" || step.session == "memory-behind";
    // The memory service gives up on a judge after 90 s, so there is no use in
    // keeping memory busy for longer.
    const auto deadline =
        steady_clock::now() +
        (step.session == "memory-behind" ? seconds(85) : seconds(600));
    for (;;) {
      if (step.session == "memory")
        waitWhilePressured(stop, deadline);
      try {
        return chatCompletion(step, stop, "", "local", "", &worker, background);
      } catch (const Inference::Yielded &) {
        if (stop.load() || steady_clock::now() >= deadline)
          throw runtime_error("Stopped while a chat had the model");
        this_thread::sleep_for(milliseconds(50));
      }
    }
  }
};

unique_ptr<Provider> localProvider(const string &source, const string &root,
                                   const atomic_bool &stop) {
  return make_unique<Local>(source, root, stop);
}
