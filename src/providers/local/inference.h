#pragma once
#include "net/http.h"
#include <memory>

// The model and its queue live entirely inside the ACP process.
class Inference {
  struct State;
  std::unique_ptr<State> state;

public:
  Inference();
  ~Inference();
  void start(const std::string &model);
  void complete(const std::string &body, const std::atomic_bool &stop,
                const LineHandler &line);
};
