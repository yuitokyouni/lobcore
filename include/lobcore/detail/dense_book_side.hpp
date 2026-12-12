#pragma once

#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

#include <lobcore/types.hpp>

namespace lobcore::detail {

// 価格レベル配列 + レベル内 FIFO（連続スロット + free list）+ 占有ビットマップ。
class DenseBookSide {
 public:
  explicit DenseBookSide(bool best_is_highest_price) : best_is_highest_price_(best_is_highest_price) {}

  struct RestingOrder {
    OrderId       id;
    Qty           qty;
    std::uint64_t seq;
  };

  bool empty() const noexcept { return level_count_ == 0; }

  std::optional<Price> best_price() const;

  // Preparation changes capacities only. No intervening mutation is allowed.
  std::uint32_t prepare_rest(Price price, Qty qty);
  void add_resting(OrderId id, Price price, Qty qty, std::uint64_t seq) noexcept;
  void prepare_removals(std::size_t count);
  void reduce(Price price, std::uint32_t index, Qty qty) noexcept;
  Qty quantity(std::uint32_t index) const noexcept { return pool_[index].qty; }

  Qty level_qty_at(Price price) const;
  std::vector<RestingOrder> makers_at(Price price) const;

  template <typename Fn>
  void for_each_price(Fn&& visit) const {
    for (std::size_t n = 0; n < bitmap_.size(); ++n) {
      const auto w = best_is_highest_price_ ? bitmap_.size() - 1 - n : n;
      auto bits = bitmap_[w];
      while (bits) {
        const int bit = best_is_highest_price_ ? 63 - std::countl_zero(bits)
                                               : std::countr_zero(bits);
        const auto price = min_price_ + static_cast<Price>(w * 64 + bit);
        if (!visit(price)) return;
        bits &= ~(1ULL << bit);
      }
    }
  }

  template <typename Fn>
  void for_each_node(Price price, Fn&& visit) const {
    for (auto i = levels_[price_index(price)].head; i != kNull; i = pool_[i].next) {
      const auto& node = pool_[i];
      visit(i, RestingOrder{node.id, node.qty, node.seq});
    }
  }

  template <typename Fn>
  void for_each_level(Fn&& fn) const {
    for_each_price([&](Price price) {
      fn(price, makers_at(price));
      return true;
    });
  }

  bool level_nonempty(Price price) const;

  DenseBookSide(const DenseBookSide&)            = default;
  DenseBookSide& operator=(const DenseBookSide&) = default;
  DenseBookSide(DenseBookSide&&)                 = default;
  DenseBookSide& operator=(DenseBookSide&&)      = default;

 private:
  static constexpr std::uint32_t kNull = UINT32_MAX;

  struct Node {
    OrderId       id   = 0;
    Qty           qty  = 0;
    std::uint64_t seq  = 0;
    std::uint32_t prev = kNull;
    std::uint32_t next = kNull;
  };

  struct Level {
    std::uint32_t head      = kNull;
    std::uint32_t tail      = kNull;
    Qty           total_qty = 0;
  };

  void grow_to_include(Price price);
  void set_bit(std::size_t index);
  void clear_bit(std::size_t index);
  bool bit_set(std::size_t index) const;

  std::size_t price_index(Price price) const noexcept {
    return static_cast<std::size_t>(price - min_price_);
  }

  std::uint32_t alloc_node();
  void          free_node(std::uint32_t index);
  void          unlink_node(Price price, std::uint32_t index);
  void          rebuild_bitmap();

  bool                     best_is_highest_price_ = false;
  Price                    min_price_               = 0;
  Price                    max_price_               = -1;
  std::size_t              level_count_             = 0;
  std::vector<Level>       levels_;
  std::vector<std::uint64_t> bitmap_;
  std::vector<Node>        pool_;
  std::vector<std::uint32_t> free_nodes_;
};

}  // namespace lobcore::detail
