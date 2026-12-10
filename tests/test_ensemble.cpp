#include <catch2/catch_test_macros.hpp>

#include <lobcore/kernel/ensemble.hpp>

#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using namespace lobcore;

namespace {
std::unique_ptr<Kernel> scenario(std::uint64_t seed, bool pro_rata = false) {
  KernelConfig config;
  config.master_seed = seed;
  config.end_time = 30;
  auto kernel = std::make_unique<Kernel>(config);
  std::unique_ptr<AllocationRule> rule = std::make_unique<PriceTimePriority>();
  if (pro_rata) rule = std::make_unique<ProRata>();
  kernel->add_market(std::make_unique<ContinuousMarket>(std::move(rule)));
  auto* k = kernel.get();
  k->add_batch_agents([k, seq = OrderId{0}](const BatchObservation& obs) mutable {
    BatchAction action;
    action.next_wakeups = {obs.now < 28 ? obs.now + 2 : 0};
    const Price price = 100 + static_cast<Price>(k->rng_for(0, 0).next_u64() % 3);
    for (const auto side : {Side::Sell, Side::Sell, Side::Buy}) {
      action.orders.push_back({0, 0, AddLimit{++seq, side, price, 3, obs.now}});
    }
    return action;
  }, 1);
  k->schedule(1, AgentWakeup{0});
  return kernel;
}
}

TEST_CASE("ensemble preserves serial logs RNG and final market state") {
  for (const int threads : {1, 2, 4}) {
    if (threads > 1 && !openmp_enabled()) continue;
    std::vector<std::unique_ptr<Kernel>> owned;
    std::vector<Kernel*> jobs;
    for (std::size_t i = 0; i < 12; ++i) {
      owned.push_back(scenario(i % 3, i % 2 != 0));
      jobs.push_back(owned.back().get());
    }
    run_kernels(jobs, threads);
    for (std::size_t i = 0; i < jobs.size(); ++i) {
      auto reference = scenario(i % 3, i % 2 != 0);
      reference->run();
      REQUIRE_FALSE(jobs[i]->emitted_log().empty());
      CHECK(jobs[i]->emitted_log() == reference->emitted_log());
      CHECK(jobs[i]->market_state_hash(0) == reference->market_state_hash(0));
      CHECK(jobs[i]->rng_for(0, 0).next_u64() == reference->rng_for(0, 0).next_u64());
    }
  }
}

TEST_CASE("ensemble validates inputs before running any kernel") {
  auto kernel = scenario(42);
  std::vector<Kernel*> duplicate{kernel.get(), kernel.get()};
  std::vector<Kernel*> null{kernel.get(), nullptr};
  CHECK_THROWS_AS(run_kernels(duplicate), std::invalid_argument);
  CHECK_THROWS_AS(run_kernels(null), std::invalid_argument);
  CHECK_THROWS_AS(run_kernels({}, 0), std::invalid_argument);
  CHECK(kernel->events_processed() == 0);
  CHECK_NOTHROW(run_kernels({}));
  if (!openmp_enabled()) CHECK_THROWS_AS(run_kernels({}, 2), std::runtime_error);
}

TEST_CASE("ensemble collects worker exceptions and finishes other kernels") {
  Kernel bad;
  bad.add_batch_agents([](const BatchObservation&) -> BatchAction {
    throw std::invalid_argument("test failure");
  }, 1);
  bad.schedule(1, AgentWakeup{0});
  auto good = scenario(42);
  std::vector<Kernel*> jobs{good.get(), &bad};
  try {
    run_kernels(jobs, openmp_enabled() ? 2 : 1);
    FAIL("worker exception was lost");
  } catch (const KernelRunError& error) {
    CHECK(error.index() == 1);
    CHECK_THROWS_AS(std::rethrow_exception(error.cause()), std::invalid_argument);
  }
  CHECK_FALSE(good->emitted_log().empty());
}

TEST_CASE("OpenMP executes native callbacks on multiple threads") {
  if (!openmp_enabled()) return;
  std::set<std::thread::id> seen;
  std::mutex mutex;
  std::vector<std::unique_ptr<Kernel>> owned;
  std::vector<Kernel*> jobs;
  for (int i = 0; i < 32; ++i) {
    auto kernel = std::make_unique<Kernel>();
    kernel->add_batch_agents([&](const BatchObservation&) {
      std::lock_guard lock(mutex);
      seen.insert(std::this_thread::get_id());
      return BatchAction{{}, {0}};
    }, 1);
    kernel->schedule(1, AgentWakeup{0});
    jobs.push_back(kernel.get());
    owned.push_back(std::move(kernel));
  }
  run_kernels(jobs, 2);
  CHECK(seen.size() == 2);
}
