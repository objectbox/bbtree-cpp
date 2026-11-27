// A copy of the first entry at or past a bound, read mostly without a latch
// (the Rust crate's `first_copied`): a seek, what a versioned read does many
// times a query, into the leaves every thread is reading. As a lookup copies
// its value unlatched (`latched_tree::get_copied`, D57), a copied first
// places the bound among the descent's leaf's keys by their inline keys,
// searches the keys that tie with it on copies (P49), copies the entry it
// found, and keeps the copy if the leaf's version is unchanged after.
//
// - One leaf: the descent's leaf holds the first entry unless the bound sorts
//   past every key in it, when the next leaf's head does. That, a seek with
//   no bound, a bound outside what every key shares (D50), keys not ordered
//   by their own bytes, or a leaf that changed meanwhile, sends the seek the
//   latched way: a scan from the bound (`scan.hpp`) that stops at its first
//   entry.
// - No latch is taken otherwise, so seekers write nothing to the leaves they
//   read (09-concurrency.md, principle 3).
#pragma once

#include <bbtree/detail/latched/latched_tree.hpp>
#include <bbtree/detail/latched/optimistic.hpp>
#include <bbtree/detail/latched/scan.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace bbtree::detail {

// Where a seek starts: at its bound's key, or past it.
enum class seek_start : std::uint8_t { at_bound, past_bound };

template <class T>
class copied_first {
  using K = typename T::key_type;
  using V = typename T::mapped_type;
  using reads = racing_node_reads<T>;
  using entry = std::pair<K, V>;
  static_assert(std::is_trivially_copyable_v<K> && std::is_trivially_copyable_v<V>);

 public:
  explicit copied_first(const latched_tree<T>& tree) noexcept : tree_(tree) {}

  // The first entry, the latched way.
  std::optional<entry> first() const { return first_latched<K>(nullptr, seek_start::at_bound); }

  // The first entry not ordered before `bound`, or with `past_bound` the
  // first ordered after it.
  template <class Q>
  std::optional<entry> from(const Q& bound, seek_start start) const {
    if (!tree_.has_root()) {
      return std::nullopt;
    }
    if constexpr (reads::orders_by_own_bytes && search_key<T, Q>::compares_inline) {
      if (auto copied = unlatched(search_key<T, Q>(bound), start)) {
        return copied;
      }
    }
    return first_latched(&bound, start);
  }

 private:
  // The first entry read from the descent's leaf at the version the descent
  // read it at; none where that leaf doesn't settle it, which the latched way
  // then does. Inlined, as `latched_tree::find_unlatched` is.
  template <class Q>
  [[gnu::always_inline]] std::optional<entry> unlatched(const search_key<T, Q>& key,
                                                        seek_start start) const noexcept {
    const auto found = tree_.template descend<leaf_mode::optimistic>(key);
    if (!found) {
      // Outside what every key shares: before or after every key, which the
      // latched way tells.
      return std::nullopt;
    }
    const leaf_node<T> leaf = found->leaf.leaf();
    if (found->at_separator) {
      // The bound matched the separator left of the leaf: the head's key,
      // unless the head went since, so the head is confirmed on a copy. A
      // head at the bound is the first entry if the seek starts there; a head
      // past the bound is the first entry, every other key of the leaf being
      // past the head; a head before the bound is no longer where the bound
      // belongs.
      const bool held = reads::has_head(leaf);
      const auto key_bytes = reads::copy_bytes(leaf.head_key_slot().slot(0));
      const auto value_bytes = reads::copy_bytes(leaf.head_value_address());
      if (!found->leaf.is_unchanged() || !held) {
        return std::nullopt;
      }
      const std::weak_ordering ordering = key.cmp_full(std::bit_cast<K>(key_bytes));
      if (ordering < 0 || (ordering == 0 && start == seek_start::at_bound)) {
        return entry(std::bit_cast<K>(key_bytes), std::bit_cast<V>(value_bytes));
      }
      if (ordering > 0) {
        return std::nullopt;
      }
      // The head is the bound, which the seek starts past: the first of the
      // leaf's keys after the head, found as below.
    }
    // The keys whose inline keys tie with the bound's, compared on copies;
    // the keys before them are before the bound, those after them past it.
    const leaf_candidate candidate = reads::candidate(leaf, key);
    std::size_t first = candidate.index;
    if (candidate.found != leaf_candidate::kind::absent) {
      const auto tie =
          reads::find_tied(leaf, key, found->leaf.version(), candidate.index, candidate.ties_end);
      if (tie.leaf_changed) {
        return std::nullopt;
      }
      first = tie.found && start == seek_start::past_bound ? tie.index + 1 : tie.index;
    }
    if (first >= candidate.len) {
      // Every key of the leaf is before the bound, or at it: the first entry
      // is the next leaf's head, if any.
      return std::nullopt;
    }
    const auto key_bytes = reads::copy_bytes(leaf.key_address(first));
    const auto value_bytes = reads::copy_bytes(leaf.value_address(first));
    if (!found->leaf.is_unchanged()) {
      return std::nullopt;
    }
    return entry(std::bit_cast<K>(key_bytes), std::bit_cast<V>(value_bytes));
  }

  // The first entry the latched way: the first a scan from `bound` visits
  // (from the first entry without one), past an entry at the bound if the
  // seek starts past it. Out of line: the unlatched way settles most seeks.
  template <class Q>
  [[gnu::noinline]] std::optional<entry> first_latched(const Q* bound, seek_start start) const {
    std::optional<entry> first;
    auto visit = [&](const K& key, const V& value) {
      if (start == seek_start::past_bound && !T::order::less(*bound, key)) {
        return true;
      }
      first.emplace(key, value);
      return false;
    };
    latched_scan<T>(tree_).from(bound, visit);
    return first;
  }

  const latched_tree<T>& tree_;
};

}  // namespace bbtree::detail
