#pragma once
#include <string>
#include <sys/types.h>

// Owns one llama.cpp worker for the lifetime of this ACP connection.
class Inference {
  pid_t pid = -1;
  std::string directory;

public:
  std::string socket;
  void start(const char *binary, const char *model);
  ~Inference();
  Inference() = default;
  Inference(const Inference &) = delete;
  Inference &operator=(const Inference &) = delete;
};
int run_model(char **argv);
