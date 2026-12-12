#include <benchmark/benchmark.h>
#include <lobcore/kernel/kernel.hpp>

using namespace lobcore;

namespace {
constexpr int orders = 4000;
constexpr Timestamp branch_time = 3601;
std::unique_ptr<Kernel> make_market() {
  auto k = std::make_unique<Kernel>();
  k->add_market(std::make_unique<ContinuousMarket>());
  for (int i = 1; i <= orders; ++i) {
    k->schedule(i, OrderDelivery{0, 0, AddLimit{static_cast<OrderId>(i),
        i % 2 ? Side::Sell : Side::Buy, 100, 2, i - 1}});
  }
  return k;
}
// Both include setup, execution, log storage, copying and destruction. Serial
// execution isolates prefix reuse from OpenMP speedups. No Python callbacks.
void BM_RerunFromStart(benchmark::State& state) {
  for (auto _ : state) {
    (void)_;
    for (int i = 0; i < state.range(0); ++i) {
      auto k = make_market();
      k->run();
      benchmark::DoNotOptimize(k->market_state_hash(0));
    }
  }
}
void BM_CheckpointFork(benchmark::State& state) {
  for (auto _ : state) {
    (void)_;
    auto root = make_market();
    root->run_until(branch_time);
    for (int i = 0; i < state.range(0); ++i) {
      auto child = root->fork();
      child->run();
      benchmark::DoNotOptimize(child->market_state_hash(0));
    }
  }
}
}
BENCHMARK(BM_RerunFromStart)->Arg(16)->Arg(100)->UseRealTime();
BENCHMARK(BM_CheckpointFork)->Arg(16)->Arg(100)->UseRealTime();
BENCHMARK_MAIN();
