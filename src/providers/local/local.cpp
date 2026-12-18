#include "inference.h"
#include "providers/completion.h"
#include "providers/provider.h"
using namespace std;
class Local final : public Provider {
  Inference worker;
  const string file;

public:
  Local(const string &file, const string &root, const atomic_bool &stop)
      : Provider("native", "Local GGUF", root, stop), file(file) {}
  string start() override {
    worker.start(file);
    return "local";
  }
  common_chat_msg generate(const Generation &step) override {
    return chatCompletion(step, stopped, "", "local", "", &worker);
  }
};

unique_ptr<Provider> localProvider(const string &source, const string &root,
                                   const atomic_bool &stop) {
  return make_unique<Local>(source, root, stop);
}
