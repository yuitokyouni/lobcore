#include <lobcore/kernel/ensemble.hpp>

#include <algorithm>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lobcore {

KernelRunError::KernelRunError(std::size_t index, std::exception_ptr cause)
    : std::runtime_error("kernel " + std::to_string(index) + " failed"),
      index_(index), cause_(std::move(cause)) {}

bool openmp_enabled() noexcept {
#ifdef _OPENMP
  return true;
#else
  return false;
#endif
}

void run_kernels(std::span<Kernel* const> kernels, int threads) {
  if (threads < 1) {
    throw std::invalid_argument("threads must be >= 1");
  }
  if (threads > 1 && !openmp_enabled()) {
    throw std::runtime_error("OpenMP is disabled; rebuild with LOBCORE_ENABLE_OPENMP=ON");
  }
  if (kernels.size() > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
    throw std::length_error("too many kernels");
  }
  std::unordered_set<Kernel*> unique;
  for (auto* kernel : kernels) {
    if (!kernel || !unique.insert(kernel).second) {
      throw std::invalid_argument("kernels must be non-null and distinct");
    }
  }
  if (kernels.empty()) {
    return;
  }
  const auto count = static_cast<std::ptrdiff_t>(kernels.size());
  std::vector<std::exception_ptr> errors(kernels.size());
  const auto run_one = [&](std::ptrdiff_t i) {
    try {
      kernels[i]->run();
    } catch (...) {
      errors[i] = std::current_exception();
    }
  };
  if (threads == 1) {
    for (std::ptrdiff_t i = 0; i < count; ++i) {
      run_one(i);
    }
  } else {
#ifdef _OPENMP
    const int team = static_cast<int>(std::min<std::ptrdiff_t>(threads, count));
#pragma omp parallel for schedule(static) num_threads(team)
    for (std::ptrdiff_t i = 0; i < count; ++i) {
      run_one(i);
    }
#endif
  }
  for (std::size_t i = 0; i < errors.size(); ++i) {
    if (errors[i]) {
      throw KernelRunError(i, errors[i]);
    }
  }
}

}  // namespace lobcore
