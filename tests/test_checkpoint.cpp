#include <catch2/catch_test_macros.hpp>
#include <lobcore/kernel/ensemble.hpp>

using namespace lobcore;

namespace {
struct StatefulAgent final : Agent {
  int calls = 0;
  std::unique_ptr<Agent> clone() const override { return std::make_unique<StatefulAgent>(*this); }
  void on_notification(const NotificationPayload&, const KernelView&, AgentContext&) override {}
  void on_wakeup(const KernelView& view, AgentContext& ctx) override {
    ++calls;
    const auto noise = ctx.rng(7).normal(0, 1);
    ctx.submit(0, AddLimit{static_cast<OrderId>(calls), calls % 2 ? Side::Sell : Side::Buy,
                          100, 1 + static_cast<Qty>(noise > 0), view.now()});
    if (calls < 8) (void)ctx.schedule_wakeup(view.now() + 2);
  }
};
std::unique_ptr<Kernel> market() {
  auto k = std::make_unique<Kernel>(KernelConfig{.end_time = 20, .max_events = {}, .master_seed = 42});
  k->add_market(std::make_unique<ContinuousMarket>());
  k->add_agent(std::make_unique<StatefulAgent>());
  k->schedule(1, AgentWakeup{0});
  return k;
}
}

TEST_CASE("Checkpoint continuation and forks reproduce uninterrupted history") {
  auto reference = market();
  reference->run();
  auto root = market();
  root->run_until(8); // deliveries at 8 have not happened; spare normal is cached
  const auto prefix = root->emitted_log();
  auto a = root->fork();
  auto b = root->fork();
  a->run_until(12);
  auto nested = a->fork();
  Kernel* jobs[] = {a.get(), b.get(), nested.get()};
  run_kernels(jobs, openmp_enabled() ? 2 : 1);
  const auto expected_next_normal = reference->rng_for(0, 7).normal(0, 1);
  for (auto* job : jobs) {
    CHECK(job->emitted_log() == reference->emitted_log());
    CHECK(job->market_state_hash(0) == reference->market_state_hash(0));
    CHECK(job->events_processed() == reference->events_processed());
    REQUIRE(job->processed_events().size() == reference->processed_events().size());
    for (std::size_t i = 0; i < job->processed_events().size(); ++i) {
      CHECK(job->processed_events()[i].seq == reference->processed_events()[i].seq);
      CHECK(job->processed_events()[i].time == reference->processed_events()[i].time);
    }
    CHECK(job->rng_for(0, 7).normal(0, 1) == expected_next_normal);
  }
  CHECK(root->emitted_log() == prefix);
  root->run();
  CHECK(root->emitted_log() == reference->emitted_log());
  root->run();
  CHECK(root->emitted_log() == reference->emitted_log());
}

TEST_CASE("Drop one pending add without renumbering unrelated events or touching RNG") {
  auto root = market();
  root->run_until(2);
  REQUIRE(root->pending_orders().size() == 1);
  const auto pending = root->pending_orders().front();
  auto absent = root->fork();
  CHECK(absent->drop_pending_order(pending.event_seq));
  CHECK_FALSE(absent->drop_pending_order(pending.event_seq));
  CHECK(root->pending_orders().size() == 1);
  root->run();
  absent->run();
  CHECK(absent->emitted_log() != root->emitted_log());
  CHECK(absent->rng_for(0, 7).next_u64() == root->rng_for(0, 7).next_u64());
  CHECK(absent->events_processed() + 1 == root->events_processed());
}

TEST_CASE("Checkpoint includes all RNG maps and cached normal values") {
  Kernel k;
  (void)k.sentinel_rng(5).normal(0, 1);
  (void)k.rng_for(900, 4).normal(0, 1);
  auto child = k.fork();
  CHECK(k.sentinel_rng(5).normal(0, 1) == child->sentinel_rng(5).normal(0, 1));
  CHECK(k.rng_for(900, 4).normal(0, 1) == child->rng_for(900, 4).normal(0, 1));
  CHECK(k.rng_for(901, 9).next_u64() == child->rng_for(901, 9).next_u64());
}

TEST_CASE("Checkpoint boundaries preserve a whole same-time wakeup batch") {
  Kernel k;
  std::vector<std::size_t> sizes;
  auto ids = k.add_batch_agents([&](const BatchObservation& obs) {
    sizes.push_back(obs.agent_ids.size());
    BatchAction action;
    action.next_wakeups.resize(obs.agent_ids.size(), 0);
    return action;
  }, 3);
  for (auto id : ids) k.schedule(5, AgentWakeup{id});
  k.run_until(5);
  CHECK(sizes.empty());
  CHECK_THROWS_AS(k.fork(), std::logic_error); // callback must be explicitly rebound
  k.run_until(6);
  CHECK(sizes == std::vector<std::size_t>{3});
  CHECK_THROWS_AS(k.run_until(5), std::invalid_argument);
}

TEST_CASE("Unsupported agents fail explicitly instead of sharing mutable state") {
  struct Unclonable final : Agent {
    void on_wakeup(const KernelView&, AgentContext&) override {}
    void on_notification(const NotificationPayload&, const KernelView&, AgentContext&) override {}
  };
  Kernel k;
  k.add_agent(std::make_unique<Unclonable>());
  CHECK_THROWS_AS(k.fork(), std::logic_error);
}

TEST_CASE("Continuation respects lifetime max_events without resetting logs") {
  KernelConfig config;
  config.max_events = 3;
  Kernel k(config);
  k.add_market(std::make_unique<ContinuousMarket>(std::make_unique<ProRata>()));
  for (int i = 1; i <= 5; ++i) {
    k.schedule(i, OrderDelivery{0, 0, AddLimit{static_cast<OrderId>(i), Side::Sell, 100, 1, i - 1}});
  }
  k.run_until(3);
  auto child = k.fork();
  k.run();
  child->run();
  CHECK(k.events_processed() == 3);
  CHECK(k.emitted_log().size() == 3);
  CHECK(child->emitted_log() == k.emitted_log());
  k.run();
  CHECK(k.events_processed() == 3);
  REQUIRE(k.peek_next());
  CHECK(k.peek_next()->time == 4);
}

TEST_CASE("Fork clones mutable allocation policy state and rebinds log writer") {
  struct CountingRule final : AllocationRule {
    mutable int calls = 0;
    std::unique_ptr<AllocationRule> clone() const override {
      return std::make_unique<CountingRule>(*this);
    }
    AllocateResult allocate_level(const LevelMaker* makers, std::size_t count, Qty take) const override {
      ++calls;
      return PriceTimePriority{}.allocate_level(makers, count, take);
    }
  };
  Kernel k;
  auto policy = std::make_unique<CountingRule>();
  auto* original = policy.get();
  k.add_market(std::make_unique<ContinuousMarket>(std::move(policy)));
  k.schedule(1, OrderDelivery{0, 0, AddLimit{1, Side::Sell, 100, 5, 0}});
  k.schedule(2, OrderDelivery{0, 0, AddLimit{2, Side::Buy, 100, 2, 1}});
  k.run_until(2);
  auto child = k.fork();
  child->run();
  CHECK(original->calls == 0);
  CHECK(k.market(0).remaining(1) == 5);
  CHECK(child->market(0).remaining(1) == 3);
  k.run();
  CHECK(original->calls == 1);
  CHECK(k.emitted_log() == child->emitted_log());
  CHECK(k.emitted_log().back().seq == child->emitted_log().back().seq);
}

TEST_CASE("Checkpoint preserves latency overrides and every market") {
  Kernel k;
  k.add_market(std::make_unique<ContinuousMarket>());
  k.add_market(std::make_unique<ContinuousMarket>(std::make_unique<ProRata>()));
  k.add_agent(std::make_unique<StatefulAgent>());
  k.latency().set_agent_delay(0, 4);
  k.schedule(1, AgentWakeup{0});
  k.schedule(3, OrderDelivery{0, 1, AddLimit{88, Side::Sell, 110, 2, 0}});
  k.run_until(2);
  auto child = k.fork();
  k.run();
  child->run();
  CHECK(k.emitted_log() == child->emitted_log());
  for (MarketId id = 0; id < 2; ++id) CHECK(k.market_state_hash(id) == child->market_state_hash(id));
}

TEST_CASE("Pending-order intervention identifies a delivery even when order IDs repeat") {
  Kernel k;
  k.add_market(std::make_unique<ContinuousMarket>());
  k.add_market(std::make_unique<ContinuousMarket>());
  k.schedule(3, OrderDelivery{0, 0, AddLimit{1, Side::Sell, 100, 2, 0}});
  k.schedule(3, OrderDelivery{0, 1, AddLimit{1, Side::Sell, 100, 2, 0}});
  k.schedule(4, OrderDelivery{0, 0, CancelOrder{1}});
  auto child = k.fork();
  const auto pending = child->pending_orders();
  REQUIRE(pending.size() == 2);
  CHECK(pending[0].event_seq < pending[1].event_seq);
  CHECK(child->drop_pending_order(pending[1].event_seq));
  CHECK_FALSE(child->drop_pending_order(2)); // a cancel is not an add
  CHECK(child->pending_orders().front().market_id == 0);
  child->run();
  CHECK_FALSE(child->market(0).remaining(1));
  CHECK_FALSE(child->market(1).remaining(1));
  k.run();
  CHECK(k.market(1).remaining(1) == 2);
}

TEST_CASE("Checkpoint prefix reuse agrees with rerunning the benchmark workload") {
  auto make = [] {
    auto k = std::make_unique<Kernel>();
    k->add_market(std::make_unique<ContinuousMarket>());
    for (int i = 1; i <= 4000; ++i) {
      k->schedule(i, OrderDelivery{0, 0, AddLimit{static_cast<OrderId>(i),
          i % 2 ? Side::Sell : Side::Buy, 100, 2, i - 1}});
    }
    return k;
  };
  auto expected = make();
  expected->run();
  auto root = make();
  root->run_until(3601);
  for (int i = 0; i < 3; ++i) {
    auto child = root->fork();
    child->run();
    CHECK(child->emitted_log() == expected->emitted_log());
    CHECK(child->market_state_hash(0) == expected->market_state_hash(0));
  }
}
