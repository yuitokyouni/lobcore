#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <lobcore/allocation.hpp>
#include <lobcore/book.hpp>
#include <lobcore/event_log.hpp>
#include <lobcore/kernel/batch.hpp>
#include <lobcore/kernel/config.hpp>
#include <lobcore/kernel/event.hpp>
#include <lobcore/kernel/kernel.hpp>
#include <lobcore/kernel/market.hpp>
#include <lobcore/kernel/order_message.hpp>
#include <lobcore/kernel/rng.hpp>
#include <lobcore/types.hpp>

#include "kernel_bridge.hpp"

namespace py = pybind11;
using lobcore::python::BoundKernel;
using lobcore::python::BoundRng;

namespace {

py::bytes log_to_bytes(const std::vector<lobcore::LogRecord>& log) {
  if (log.empty()) {
    return py::bytes();
  }
  // Serialize fields into zeroed records. C++ memberwise copies are not required
  // to preserve padding, so do not export vector storage as an object dump.
  using lobcore::LogRecord;
  std::string bytes(log.size() * sizeof(LogRecord), '\0');
  for (std::size_t i = 0; i < log.size(); ++i) {
    const auto& rec = log[i];
    char* destination = bytes.data() + i * sizeof(LogRecord);
    const auto copy = [destination](std::size_t offset, const auto& value) {
      std::memcpy(destination + offset, &value, sizeof(value));
    };
    copy(offsetof(LogRecord, seq), rec.seq);
    copy(offsetof(LogRecord, kind), rec.kind);
    copy(offsetof(LogRecord, side), rec.side);
    copy(offsetof(LogRecord, reason), rec.reason);
    copy(offsetof(LogRecord, decided_at), rec.decided_at);
    copy(offsetof(LogRecord, received_at), rec.received_at);
    copy(offsetof(LogRecord, order_id), rec.order_id);
    copy(offsetof(LogRecord, maker_id), rec.maker_id);
    copy(offsetof(LogRecord, price), rec.price);
    copy(offsetof(LogRecord, qty), rec.qty);
    copy(offsetof(LogRecord, best_bid_price), rec.best_bid_price);
    copy(offsetof(LogRecord, best_bid_qty), rec.best_bid_qty);
    copy(offsetof(LogRecord, best_ask_price), rec.best_ask_price);
    copy(offsetof(LogRecord, best_ask_qty), rec.best_ask_qty);
  }
  return py::bytes(bytes);
}

lobcore::BatchAction call_python_step(const py::object& step_fn,
                                      const lobcore::BatchObservation& obs) {
  py::gil_scoped_acquire gil;
  py::object result = step_fn(obs);
  return result.cast<lobcore::BatchAction>();
}

}  // namespace

PYBIND11_MODULE(_core, m) {
  m.doc() = "lobcore Python bindings (Stage 5)";
  m.attr("LOG_RECORD_SIZE") = sizeof(lobcore::LogRecord);
  m.attr("LOG_RECORD_ALIGN") = alignof(lobcore::LogRecord);

  py::enum_<lobcore::Side>(m, "Side")
      .value("Buy", lobcore::Side::Buy)
      .value("Sell", lobcore::Side::Sell);

  py::class_<lobcore::Level>(m, "Level")
      .def(py::init<>())
      .def_readwrite("price", &lobcore::Level::price)
      .def_readwrite("qty", &lobcore::Level::qty);

  py::class_<lobcore::Order>(m, "Order")
      .def(py::init<>())
      .def_readwrite("id", &lobcore::Order::id)
      .def_readwrite("side", &lobcore::Order::side)
      .def_readwrite("price", &lobcore::Order::price)
      .def_readwrite("qty", &lobcore::Order::qty)
      .def_readwrite("decided_at", &lobcore::Order::decided_at);

  py::class_<lobcore::Trade>(m, "Trade")
      .def_readonly("maker_id", &lobcore::Trade::maker_id)
      .def_readonly("taker_id", &lobcore::Trade::taker_id)
      .def_readonly("price", &lobcore::Trade::price)
      .def_readonly("qty", &lobcore::Trade::qty);

  py::class_<lobcore::OrderBook>(m, "OrderBook")
      .def(py::init<>())
      .def("add_limit", &lobcore::OrderBook::add_limit)
      .def("cancel", &lobcore::OrderBook::cancel)
      .def("best_bid", &lobcore::OrderBook::best_bid)
      .def("best_ask", &lobcore::OrderBook::best_ask)
      .def("remaining", &lobcore::OrderBook::remaining)
      .def("state_hash", &lobcore::OrderBook::state_hash);

  py::class_<BoundRng>(m, "Rng")
      .def("next_u64", [](BoundRng& rng) { return rng.stream().next_u64(); })
      .def("uniform", [](BoundRng& rng) { return rng.stream().uniform(); })
      .def("normal", [](BoundRng& rng, double mu, double sigma) { return rng.stream().normal(mu, sigma); })
      .def("__deepcopy__", [](const BoundRng& rng, py::dict memo) {
        auto owner = py::module_::import("copy").attr("deepcopy")(py::cast(rng.owner), memo)
                         .cast<std::shared_ptr<BoundKernel>>();
        return BoundRng{std::move(owner), rng.agent, rng.component, rng.sentinel};
      })
      .def("exponential", [](BoundRng& rng, double rate) { return rng.stream().exponential(rate); })
      .def("uniform_array", [](BoundRng& handle, std::size_t n) {
        auto& rng = handle.stream();
        py::array_t<double> out(static_cast<py::ssize_t>(n));
        auto buf = out.mutable_unchecked<1>();
        for (std::size_t i = 0; i < n; ++i) {
          buf(i) = rng.uniform();
        }
        return out;
      });

  py::class_<lobcore::MarketSnapshot>(m, "MarketSnapshot")
      .def(py::init<>())
      .def_readwrite("best_bid", &lobcore::MarketSnapshot::best_bid)
      .def_readwrite("best_ask", &lobcore::MarketSnapshot::best_ask);

  py::class_<lobcore::BatchObservation>(m, "BatchObservation")
      .def(py::init<>())
      .def_readwrite("now", &lobcore::BatchObservation::now)
      .def_readwrite("agent_ids", &lobcore::BatchObservation::agent_ids)
      .def_readwrite("markets", &lobcore::BatchObservation::markets);

  py::class_<lobcore::AddLimit>(m, "AddLimit")
      .def(py::init<>())
      .def_readwrite("id", &lobcore::AddLimit::id)
      .def_readwrite("side", &lobcore::AddLimit::side)
      .def_readwrite("price", &lobcore::AddLimit::price)
      .def_readwrite("qty", &lobcore::AddLimit::qty)
      .def_readwrite("decided_at", &lobcore::AddLimit::decided_at);

  py::class_<lobcore::CancelOrder>(m, "CancelOrder")
      .def(py::init<>())
      .def_readwrite("id", &lobcore::CancelOrder::id);

  py::class_<lobcore::OrderSubmission>(m, "OrderSubmission")
      .def(py::init<>())
      .def_readwrite("agent_id", &lobcore::OrderSubmission::agent_id)
      .def_readwrite("market_id", &lobcore::OrderSubmission::market_id)
      .def_property(
          "msg",
          [](const lobcore::OrderSubmission& s) -> py::object {
            if (const auto* add = std::get_if<lobcore::AddLimit>(&s.msg)) {
              return py::cast(*add);
            }
            return py::cast(std::get<lobcore::CancelOrder>(s.msg));
          },
          [](lobcore::OrderSubmission& s, py::object obj) {
            if (py::isinstance<lobcore::AddLimit>(obj)) {
              s.msg = obj.cast<lobcore::AddLimit>();
            } else {
              s.msg = obj.cast<lobcore::CancelOrder>();
            }
          });

  py::class_<lobcore::BatchAction>(m, "BatchAction")
      .def(py::init<>())
      .def_readwrite("orders", &lobcore::BatchAction::orders)
      .def_readwrite("next_wakeups", &lobcore::BatchAction::next_wakeups);

  py::class_<lobcore::BatchRejectCounts>(m, "BatchRejectCounts")
      .def_readonly("invalid_wakeup", &lobcore::BatchRejectCounts::invalid_wakeup)
      .def_readonly("order_from_sleeping_agent",
                    &lobcore::BatchRejectCounts::order_from_sleeping_agent);

  py::class_<lobcore::PendingOrder>(m, "PendingOrder")
      .def_readonly("time", &lobcore::PendingOrder::time)
      .def_readonly("event_seq", &lobcore::PendingOrder::event_seq)
      .def_readonly("agent_id", &lobcore::PendingOrder::agent_id)
      .def_readonly("market_id", &lobcore::PendingOrder::market_id)
      .def_readonly("order", &lobcore::PendingOrder::order)
      .def_property_readonly("order_id", [](const lobcore::PendingOrder& p) { return p.order.id; });

  py::class_<lobcore::KernelConfig>(m, "KernelConfig")
      .def(py::init<>())
      .def_readwrite("end_time", &lobcore::KernelConfig::end_time)
      .def_readwrite("master_seed", &lobcore::KernelConfig::master_seed);

  m.def("openmp_enabled", &lobcore::openmp_enabled);
  m.def("run_kernels", [](const std::vector<std::shared_ptr<BoundKernel>>& kernels, int threads) {
    lobcore::python::run_bound_kernels(kernels, threads);
  }, py::arg("kernels"), py::arg("threads") = 1);

  py::class_<BoundKernel, std::shared_ptr<BoundKernel>>(m, "Kernel")
      .def(py::init<lobcore::KernelConfig>(), py::arg("config") = lobcore::KernelConfig{})
      .def(
          "add_market",
          [](BoundKernel& bound, const std::string& rule) {
            auto& k = bound.access();
            std::unique_ptr<lobcore::AllocationRule> r;
            if (rule == "pro_rata") {
              r = std::make_unique<lobcore::ProRata>();
            } else {
              r = std::make_unique<lobcore::PriceTimePriority>();
            }
            return k.add_market(std::make_unique<lobcore::ContinuousMarket>(std::move(r)));
          },
          py::arg("rule") = "price_time")
      .def(
          "add_batch_agents",
          [](BoundKernel& bound, py::object step_fn, std::size_t n) {
            auto& k = bound.access();
            return k.add_batch_agents(
                [step_fn, &bound](const lobcore::BatchObservation& obs) {
                  py::gil_scoped_acquire gil;
                  lobcore::python::CallbackScope callback(bound);
                  return call_python_step(step_fn, obs);
                },
                n);
          },
          py::arg("step_fn"), py::arg("n"))
      .def("schedule_wakeup",
           [](BoundKernel& bound, lobcore::Timestamp t, lobcore::AgentId id) {
             bound.access().schedule(t, lobcore::AgentWakeup{id});
           })
      .def("run", [](const std::shared_ptr<BoundKernel>& k) {
        lobcore::python::run_bound_kernels({k}, 1, false);
      })
      .def("run_until", [](const std::shared_ptr<BoundKernel>& k, lobcore::Timestamp until) {
        lobcore::python::run_bound_kernels({k}, 1, false, until);
      })
      .def("fork", [](const std::shared_ptr<BoundKernel>& parent, py::object step_fn) {
        if (parent->busy) throw std::runtime_error("kernel is running");
        auto& source = parent->access();
        auto child = std::make_shared<BoundKernel>(lobcore::KernelConfig{});
        lobcore::BatchStepFn callback;
        if (!step_fn.is_none()) {
          auto* bound = child.get();
          callback = [step_fn, bound](const lobcore::BatchObservation& obs) {
            py::gil_scoped_acquire gil;
            lobcore::python::CallbackScope scope(*bound);
            return call_python_step(step_fn, obs);
          };
        }
        child->kernel = std::move(*source.fork(std::move(callback)));
        return child;
      }, py::arg("step_fn") = py::none())
      .def("pending_orders", [](BoundKernel& k) { return k.access().pending_orders(); })
      .def("drop_pending_order", [](BoundKernel& k, std::uint64_t seq) {
        return k.access().drop_pending_order(seq);
      })
      .def("__deepcopy__", [](BoundKernel&, py::dict) -> py::object {
        throw py::type_error("Kernel handles must be rebound by checkpoint cloning");
      })
      .def("is_running", [](BoundKernel& k) { return k.busy; })
      .def("now", [](BoundKernel& k) { return k.access().now(); })
      .def("agent_count", [](BoundKernel& k) { return k.access().agent_count(); })
      .def("market_count", [](BoundKernel& k) { return k.access().market_count(); })
      .def("master_seed", [](BoundKernel& k) { return k.access().master_seed(); })
      .def("end_time", [](BoundKernel& k) { return k.access().end_time(); })
      .def("batch_rejects", [](BoundKernel& k) { return k.access().batch_rejects(); })
      .def("market_state_hash", [](BoundKernel& k, lobcore::MarketId id) { return k.access().market_state_hash(id); })
      .def("market_best_bid",
           [](BoundKernel& bound, lobcore::MarketId id) { return bound.access().market(id).best_bid(); })
      .def("market_best_ask",
           [](BoundKernel& bound, lobcore::MarketId id) { return bound.access().market(id).best_ask(); })
      .def("market_remaining",
           [](BoundKernel& bound, lobcore::MarketId mid, lobcore::OrderId oid) {
             return bound.access().market(mid).remaining(oid);
           })
      .def("log_bytes", [](BoundKernel& bound) { return log_to_bytes(bound.access().emitted_log()); })
      .def("suppress_agent", [](BoundKernel& k, lobcore::AgentId id) { k.access().suppress_agent(id); })
      .def("is_agent_suppressed", [](BoundKernel& k, lobcore::AgentId id) { return k.access().is_agent_suppressed(id); })
      // Stream proxies retain the kernel and check concurrent access on draws.
      .def("sentinel_rng", [](const std::shared_ptr<BoundKernel>& k, lobcore::ComponentId c) {
        (void)k->access().sentinel_rng(c);
        return BoundRng{k, 0, c, true};
      })
      .def("rng_for", [](const std::shared_ptr<BoundKernel>& k, lobcore::AgentId a, lobcore::ComponentId c) {
        (void)k->access().rng_for(a, c);
        return BoundRng{k, a, c, false};
      });
}
