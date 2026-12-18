#pragma once
#include <stdexcept>
inline void require(bool ok) {
  if (!ok)
    throw std::runtime_error("invalid or interrupted operation");
}
