#pragma once

#include <pybind11/pybind11.h>
#include <lobcore/kernel/ensemble.hpp>

#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace lobcore::python {

// Access flags and callback ownership are only read/written while holding the
// GIL. Workers touch the native kernel directly, never these Python-side flags.
struct BoundKernel {
  explicit BoundKernel(KernelConfig config) : kernel(config) {}
  Kernel kernel;
  bool busy = false;
  std::thread::id callback_thread;

  Kernel& access() {
    if (busy && callback_thread != std::this_thread::get_id()) {
      throw std::runtime_error("kernel is running; only its own callback may access it");
    }
    return kernel;
  }
};

struct CallbackScope {
  explicit CallbackScope(BoundKernel& bound) : bound_(bound) {
    bound_.callback_thread = std::this_thread::get_id();
  }
  ~CallbackScope() { bound_.callback_thread = {}; }
  BoundKernel& bound_;
};

// A retained RNG handle must enforce the same ownership check as Kernel. A raw
// Rng& obtained before a parallel call would otherwise bypass the access guard.
struct BoundRng {
  std::shared_ptr<BoundKernel> owner;
  AgentId agent;
  ComponentId component;
  bool sentinel;
  Rng& stream() {
    auto& k = owner->access();
    return sentinel ? k.sentinel_rng(component) : k.rng_for(agent, component);
  }
};

inline void run_bound_kernels(const std::vector<std::shared_ptr<BoundKernel>>& kernels,
                              int threads, bool wrap_errors = true,
                              std::optional<Timestamp> until = std::nullopt) {
  std::unordered_set<BoundKernel*> unique;
  std::vector<Kernel*> native;
  for (const auto& k : kernels) {
    if (!k || !unique.insert(k.get()).second) {
      throw std::invalid_argument("kernels must be non-null and distinct");
    }
    if (k->busy) {
      throw std::runtime_error("kernel is already running");
    }
    native.push_back(&k->kernel);
  }
  struct BusyScope {
    const std::vector<std::shared_ptr<BoundKernel>>& kernels;
    explicit BusyScope(const std::vector<std::shared_ptr<BoundKernel>>& ks) : kernels(ks) {
      for (const auto& k : kernels) k->busy = true;
    }
    ~BusyScope() {
      for (const auto& k : kernels) k->busy = false;
    }
  } busy(kernels);
  try {
    // Argument conversion, ownership and destruction happen with the GIL held.
    // Python callbacks acquire it themselves; native exchange work does not.
    pybind11::gil_scoped_release release;
    if (until) native.at(0)->run_until(*until);
    else run_kernels(native, threads);
  } catch (const KernelRunError& error) {
    if (!wrap_errors) std::rethrow_exception(error.cause());
    // The team has joined and the caller has reacquired the GIL before Python
    // exception translation or destruction of Python callback state.
    try {
      std::rethrow_exception(error.cause());
    } catch (pybind11::error_already_set& cause) {
      pybind11::raise_from(cause, PyExc_RuntimeError, error.what());
      throw pybind11::error_already_set();
    } catch (const std::exception& cause) {
      throw std::runtime_error(std::string(error.what()) + ": " + cause.what());
    }
  }
}

}  // namespace lobcore::python
