#pragma once

#include <cstddef>
#include <exception>
#include <span>
#include <stdexcept>

#include <lobcore/kernel/kernel.hpp>

namespace lobcore {

class KernelRunError : public std::runtime_error {
 public:
  KernelRunError(std::size_t index, std::exception_ptr cause);
  [[nodiscard]] std::size_t index() const noexcept { return index_; }
  [[nodiscard]] const std::exception_ptr& cause() const noexcept { return cause_; }

 private:
  std::size_t index_;
  std::exception_ptr cause_;
};

[[nodiscard]] bool openmp_enabled() noexcept;

// Each kernel and its agents/callback state must be exclusively owned for this
// call. No callback may access another running kernel or shared mutable state.
// Every job finishes (or fails) before returning. The lowest failing input index
// is reported, with its original exception. No exception escapes an OpenMP loop.
void run_kernels(std::span<Kernel* const> kernels, int threads = 1);

}  // namespace lobcore
