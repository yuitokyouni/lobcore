#include <lobcore/book.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lobcore {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime        = 1099511628211ULL;

std::uint64_t fnv1a_byte(std::uint64_t hash, std::uint8_t byte) {
  hash ^= static_cast<std::uint64_t>(byte);
  return hash * kFnvPrime;
}

std::uint64_t fnv1a_u64(std::uint64_t hash, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    hash = fnv1a_byte(hash, static_cast<std::uint8_t>((value >> shift) & 0xFFU));
  }
  return hash;
}

std::uint64_t fnv1a_i64(std::uint64_t hash, std::int64_t value) {
  return fnv1a_u64(hash, static_cast<std::uint64_t>(value));
}

}  // namespace

OrderBook::OrderBook() : bids_(true), asks_(false), rule_(std::make_shared<PriceTimePriority>()) {}

OrderBook::OrderBook(std::unique_ptr<AllocationRule> rule)
    : bids_(true),
      asks_(false),
      rule_(rule ? std::shared_ptr<AllocationRule>(std::move(rule))
                 : std::make_shared<PriceTimePriority>()) {}

OrderBook OrderBook::fork() const {
  auto policy = rule_->clone();
  if (!policy) throw std::logic_error("allocation clone returned null");
  OrderBook copy(*this);
  copy.rule_ = std::shared_ptr<AllocationRule>(std::move(policy));
  return copy;
}

std::vector<Trade> OrderBook::add_limit(const Order& order, Timestamp received_at) {
  if (order.qty <= 0) {
    ++rejects_.non_positive_qty;
    return {};
  }
  if (locations_.find(order.id) != locations_.end()) {
    ++rejects_.duplicate_order_id;
    return {};
  }
  if (has_last_received_ && received_at < last_received_at_) {
    ++rejects_.non_monotonic_timestamp;
    return {};
  }
  if (order.decided_at > received_at) {
    ++rejects_.non_monotonic_timestamp;
    return {};
  }

  auto& own = order.side == Side::Buy ? bids_ : asks_;
  auto& other = order.side == Side::Buy ? asks_ : bids_;
  struct FillRef {
    std::uint32_t node;
    bool full;
  };
  std::vector<Trade> trades;
  std::vector<FillRef> refs;
  std::vector<LevelMaker> makers;
  Qty rest = order.qty;
  std::size_t removals = 0;
  bool overflow = false;

  // Plan in price order. A later level may reject the whole order.
  other.for_each_price([&](Price price) {
    if (order.side == Side::Buy ? price > order.price : price < order.price) return false;
    const Qty take = std::min(rest, other.level_qty_at(price));
    makers.clear();
    other.for_each_node(price, [&](auto, const auto& maker) {
      makers.push_back({maker.id, maker.qty, maker.seq});
    });
    const auto allocation = rule_->allocate_level(makers.data(), makers.size(), take);
    if (allocation.status == AllocateStatus::Overflow) {
      overflow = true;
      return false;
    }

    // AllocationRule emits positive fills in maker sequence order.
    std::size_t pos = 0;
    Qty left = take;
    for (const auto& fill : allocation.fills) {
      while (pos < makers.size() && makers[pos].id != fill.maker_id) ++pos;
      if (pos == makers.size() || fill.qty <= 0 || fill.qty > left ||
          fill.qty > makers[pos].qty) {
        throw std::logic_error("invalid allocation fill");
      }
      const bool full = fill.qty == makers[pos++].qty;
      refs.push_back({locations_.at(fill.maker_id).node, full});
      trades.push_back({fill.maker_id, order.id, price, fill.qty});
      removals += full;
      left -= fill.qty;
    }
    if (left != 0) throw std::logic_error("incomplete allocation");
    rest -= take;
    return rest > 0;
  });
  if (overflow) {
    ++rejects_.allocation_overflow;
    return {};
  }

  // Prepare all capacity before touching live nodes. No map iterator survives
  // insertion: it may rehash. Integer key erasure cannot throw.
  other.prepare_removals(removals);
  if (rest > 0) {
    if (next_seq_ == std::numeric_limits<std::uint64_t>::max()) {
      throw std::overflow_error("order sequence");
    }
    const auto node = own.prepare_rest(order.price, rest);
    if (!locations_.try_emplace(order.id, Location{order.side, order.price, node}).second) {
      throw std::logic_error("duplicate resting order");
    }
  }

  auto commit = [&]() noexcept {
    for (std::size_t i = 0; i < trades.size(); ++i) {
      const auto& t = trades[i];
      other.reduce(t.price, refs[i].node, t.qty);
      if (refs[i].full) locations_.erase(t.maker_id);
    }
    if (rest > 0) own.add_resting(order.id, order.price, rest, next_seq_++);
    has_last_received_ = true;
    last_received_at_ = received_at;
  };
  commit();
  return trades;
}

bool OrderBook::cancel(OrderId id) {
  const auto it = locations_.find(id);
  if (it == locations_.end()) return false;
  const auto loc = it->second;
  auto& side = loc.side == Side::Buy ? bids_ : asks_;
  side.prepare_removals(1);
  side.reduce(loc.price, loc.node, side.quantity(loc.node));
  locations_.erase(it);
  return true;
}

std::optional<Level> OrderBook::best_bid() const {
  const auto price = bids_.best_price();
  if (!price) {
    return std::nullopt;
  }
  return Level{*price, bids_.level_qty_at(*price)};
}

std::optional<Level> OrderBook::best_ask() const {
  const auto price = asks_.best_price();
  if (!price) {
    return std::nullopt;
  }
  return Level{*price, asks_.level_qty_at(*price)};
}

std::optional<Qty> OrderBook::remaining(OrderId id) const {
  const auto loc_it = locations_.find(id);
  if (loc_it == locations_.end()) {
    return std::nullopt;
  }
  const Location& loc = loc_it->second;

  const auto& side = loc.side == Side::Buy ? bids_ : asks_;
  return side.quantity(loc.node);
}

std::optional<Side> OrderBook::resting_side(OrderId id) const {
  const auto loc_it = locations_.find(id);
  if (loc_it == locations_.end()) {
    return std::nullopt;
  }
  return loc_it->second.side;
}

std::uint64_t OrderBook::state_hash() const noexcept {
  std::uint64_t hash = kFnvOffsetBasis;

  bids_.for_each_level([&](Price price, const std::vector<detail::DenseBookSide::RestingOrder>& level) {
    hash = fnv1a_i64(hash, price);
    for (const auto& order : level) {
      hash = fnv1a_u64(hash, order.id);
      hash = fnv1a_i64(hash, order.qty);
      hash = fnv1a_u64(hash, order.seq);
    }
  });

  asks_.for_each_level([&](Price price, const std::vector<detail::DenseBookSide::RestingOrder>& level) {
    hash = fnv1a_i64(hash, price);
    for (const auto& order : level) {
      hash = fnv1a_u64(hash, order.id);
      hash = fnv1a_i64(hash, order.qty);
      hash = fnv1a_u64(hash, order.seq);
    }
  });

  hash = fnv1a_u64(hash, next_seq_);
  hash = fnv1a_u64(hash, rejects_.duplicate_order_id);
  hash = fnv1a_u64(hash, rejects_.non_positive_qty);
  hash = fnv1a_u64(hash, rejects_.non_monotonic_timestamp);
  hash = fnv1a_u64(hash, rejects_.allocation_overflow);
  return hash;
}

bool OrderBook::locations_consistent() const {
  std::size_t count = 0;
  auto check = [&](const auto& side, Side expected) {
    bool ok = true;
    side.for_each_price([&](Price price) {
      Qty total = 0;
      side.for_each_node(price, [&](auto node, const auto& maker) {
        const auto it = locations_.find(maker.id);
        if (it == locations_.end() || it->second.side != expected ||
            it->second.price != price || it->second.node != node || maker.qty <= 0 ||
            maker.qty > std::numeric_limits<Qty>::max() - total) {
          ok = false;
          return;
        }
        ++count;
        total += maker.qty;
      });
      ok = ok && total > 0 && total == side.level_qty_at(price);
      return ok;
    });
    return ok;
  };
  return check(bids_, Side::Buy) && check(asks_, Side::Sell) && count == locations_.size();
}

}  // namespace lobcore
