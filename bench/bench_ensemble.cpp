#include <benchmark/benchmark.h>
#include <lobcore/kernel/ensemble.hpp>

#include <memory>
#include <vector>

// Compare the same C++ exchange workload in serial and OpenMP. Construction is
// excluded; each iteration runs fresh kernels. Python callbacks are absent.
static void BM_IndependentKernels(benchmark::State& state) {
  const int threads = static_cast<int>(state.range(0));
  if (threads > 1 && !lobcore::openmp_enabled()) {
    state.SkipWithError("OpenMP disabled");
    return;
  }
  constexpr int jobs = 16;
  constexpr int orders = 4000;
  for (auto _ : state) {
    (void)_;
    state.PauseTiming();
    std::vector<std::unique_ptr<lobcore::Kernel>> owned;
    std::vector<lobcore::Kernel*> kernels;
    for (int job = 0; job < jobs; ++job) {
      lobcore::KernelConfig config;
      config.master_seed = static_cast<std::uint64_t>(job);
      config.end_time = orders + 1;
      auto kernel = std::make_unique<lobcore::Kernel>(config);
      kernel->add_market(std::make_unique<lobcore::ContinuousMarket>());
      for (int i = 1; i <= orders; ++i) {
        const auto side = i % 2 ? lobcore::Side::Sell : lobcore::Side::Buy;
        kernel->schedule(i, lobcore::OrderDelivery{0, 0, lobcore::AddLimit{
            static_cast<lobcore::OrderId>(i), side, 100, 3, i - 1}});
      }
      kernels.push_back(kernel.get());
      owned.push_back(std::move(kernel));
    }
    state.ResumeTiming();
    lobcore::run_kernels(kernels, threads);
    benchmark::ClobberMemory();
    state.PauseTiming();
    for (auto* k : kernels) benchmark::DoNotOptimize(k->market_state_hash(0));
    // Keep destruction out of the measured native execution interval.
    owned.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * jobs * orders);
}

BENCHMARK(BM_IndependentKernels)->Arg(1)->Arg(2)->Arg(4)->UseRealTime();
BENCHMARK_MAIN();
