#include <lobcore/detail/dense_book_side.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace lobcore::detail {

namespace {

std::size_t bitmap_words(std::size_t n_levels) {
  return (n_levels + 63) / 64;
}

template <class T>
void reserve_for(std::vector<T>& v, std::size_t extra) {
  if (extra > v.max_size() - v.size()) throw std::length_error("book capacity");
  const auto needed = v.size() + extra;
  if (needed > v.capacity()) {
    const auto growth = std::min(v.capacity(), v.max_size() - v.capacity());
    v.reserve(std::max(needed, v.capacity() + growth));
  }
}

}  // namespace

void DenseBookSide::grow_to_include(const Price price) {
  if (level_count_ == 0) {
    min_price_   = price;
    max_price_   = price;
    level_count_ = 1;
    levels_.resize(1);
    bitmap_.resize(1);
    return;
  }

  if (price >= min_price_ && price <= max_price_) {
    return;
  }

  if (price < min_price_) {
    const std::size_t add = static_cast<std::size_t>(min_price_ - price);
    levels_.insert(levels_.begin(), add, Level{});
    min_price_ = price;
  } else {
    const std::size_t new_count = static_cast<std::size_t>(price - min_price_) + 1;
    levels_.resize(new_count);
    max_price_ = price;
  }
  level_count_ = levels_.size();
  rebuild_bitmap();
}

void DenseBookSide::rebuild_bitmap() {
  bitmap_.resize(bitmap_words(levels_.size()));
  std::fill(bitmap_.begin(), bitmap_.end(), 0);
  for (std::size_t i = 0; i < levels_.size(); ++i) {
    if (levels_[i].head != kNull) {
      set_bit(i);
    }
  }
}

void DenseBookSide::set_bit(const std::size_t index) {
  bitmap_[index / 64] |= (1ULL << (index % 64));
}

void DenseBookSide::clear_bit(const std::size_t index) {
  bitmap_[index / 64] &= ~(1ULL << (index % 64));
}

bool DenseBookSide::bit_set(const std::size_t index) const {
  return (bitmap_[index / 64] & (1ULL << (index % 64))) != 0;
}

std::uint32_t DenseBookSide::alloc_node() {
  if (!free_nodes_.empty()) {
    const std::uint32_t index = free_nodes_.back();
    free_nodes_.pop_back();
    pool_[index] = Node{};
    return index;
  }
  const std::uint32_t index = static_cast<std::uint32_t>(pool_.size());
  pool_.push_back(Node{});
  return index;
}

void DenseBookSide::free_node(const std::uint32_t index) {
  pool_[index] = Node{};
  free_nodes_.push_back(index);
}

void DenseBookSide::unlink_node(const Price price, const std::uint32_t index) {
  const std::size_t li = price_index(price);
  Level&            lv = levels_[li];
  Node&             node = pool_[index];

  if (node.prev != kNull) {
    pool_[node.prev].next = node.next;
  } else {
    lv.head = node.next;
  }
  if (node.next != kNull) {
    pool_[node.next].prev = node.prev;
  } else {
    lv.tail = node.prev;
  }

  lv.total_qty -= node.qty;
  free_node(index);

  if (lv.head == kNull) {
    clear_bit(li);
  }
}

std::optional<Price> DenseBookSide::best_price() const {
  std::optional<Price> result;
  for_each_price([&](Price p) {
    result = p;
    return false;
  });
  return result;
}

std::uint32_t DenseBookSide::prepare_rest(Price price, Qty qty) {
  if (qty > std::numeric_limits<Qty>::max() - level_qty_at(price)) {
    throw std::overflow_error("level quantity");
  }
  if (!level_count_ || price < min_price_ || price > max_price_) {
    const auto low = level_count_ ? std::min(price, min_price_) : price;
    const auto high = level_count_ ? std::max(price, max_price_) : price;
    const auto span = static_cast<std::uint64_t>(high) - static_cast<std::uint64_t>(low);
    if (span >= levels_.max_size()) throw std::length_error("price span");
    const auto count = static_cast<std::size_t>(span) + 1;
    reserve_for(levels_, count - levels_.size());
    reserve_for(bitmap_, bitmap_words(count) - bitmap_.size());
  }
  if (!free_nodes_.empty()) return free_nodes_.back();
  if (pool_.size() >= kNull) throw std::length_error("node index");
  reserve_for(pool_, 1);
  return static_cast<std::uint32_t>(pool_.size());
}

void DenseBookSide::prepare_removals(std::size_t count) {
  reserve_for(free_nodes_, count);
}

void DenseBookSide::add_resting(OrderId id, Price price, Qty qty,
                                std::uint64_t seq) noexcept {
  grow_to_include(price);
  const std::size_t li = price_index(price);
  Level&            lv = levels_[li];

  const std::uint32_t index = alloc_node();
  Node&               node  = pool_[index];
  node.id                   = id;
  node.qty                  = qty;
  node.seq                  = seq;

  if (lv.head == kNull) {
    lv.head = lv.tail = index;
    set_bit(li);
  } else {
    pool_[lv.tail].next = index;
    node.prev           = lv.tail;
    lv.tail             = index;
  }
  lv.total_qty += qty;
}

void DenseBookSide::reduce(Price price, std::uint32_t index, Qty qty) noexcept {
  if (pool_[index].qty == qty) {
    unlink_node(price, index);
  } else {
    pool_[index].qty -= qty;
    levels_[price_index(price)].total_qty -= qty;
  }
}

Qty DenseBookSide::level_qty_at(const Price price) const {
  if (level_count_ == 0 || price < min_price_ || price > max_price_) {
    return 0;
  }
  const std::size_t li = price_index(price);
  if (!bit_set(li)) {
    return 0;
  }
  return levels_[li].total_qty;
}

std::vector<DenseBookSide::RestingOrder> DenseBookSide::makers_at(const Price price) const {
  std::vector<RestingOrder> out;
  if (level_count_ == 0 || price < min_price_ || price > max_price_) {
    return out;
  }
  const std::size_t li = price_index(price);
  if (!bit_set(li)) {
    return out;
  }
  for (std::uint32_t cur = levels_[li].head; cur != kNull; cur = pool_[cur].next) {
    const Node& node = pool_[cur];
    out.push_back(RestingOrder{node.id, node.qty, node.seq});
  }
  return out;
}

bool DenseBookSide::level_nonempty(const Price price) const {
  if (level_count_ == 0 || price < min_price_ || price > max_price_) {
    return false;
  }
  return bit_set(price_index(price));
}

}  // namespace lobcore::detail
