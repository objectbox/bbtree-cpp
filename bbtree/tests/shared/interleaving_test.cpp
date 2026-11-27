// Races of the shared map that real threads reach once in millions of runs,
// under a scheduler that runs the threads one at a time and switches between
// them at the latched tree's switch points (support/interleaving_schedule.hpp;
// the Rust crate's `map/shuttle_tests.rs`). Each test sets a tree up one
// operation away from the change it races, and runs two threads of a few
// operations over it, under many schedules.
#include "../support/interleaving_schedule.hpp"

#include <bbtree/map.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace {

using bbtree_test::interleaving_exploration;
using bbtree_test::interleaving_schedule;

using u64_map = bbtree::bbtree_map<std::uint64_t, std::uint64_t>;
using u64_entry = std::pair<std::uint64_t, std::uint64_t>;

// The shapes a `u64_map` of the keys `key(0)`, `key(1)`, ... inserted in
// order starts from, one change away from a change of its height (the Rust
// crate's `PlainShapes`): how many keys its root leaf holds, and the length
// at which a tree of two levels is one removal from lowering into its root
// leaf. Found by building them, outside any schedule: they follow from the
// node sizes and how nodes split and merge, which a test need not know.
struct plain_shapes {
  std::uint64_t capacity;
  std::uint64_t lowering_len;

  static std::uint64_t key(std::uint64_t index) { return 10 * (index + 1); }
  // An entry of the map, whose values are their keys.
  static u64_entry entry(std::uint64_t index) { return {key(index), key(index)}; }

  static plain_shapes probe() {
    u64_map map;
    std::uint64_t len = 0;
    while (map.leaf_lengths().size() <= 1) {
      REQUIRE(map.insert(key(len), key(len)));
      ++len;
    }
    const std::uint64_t capacity = len - 1;
    while (map.leaf_lengths().size() > 1) {
      --len;
      REQUIRE(map.remove(key(len)).has_value());
    }
    return {capacity, len + 1};
  }

  static void fill(u64_map& map, std::uint64_t len) {
    for (std::uint64_t index = 0; index < len; ++index) {
      REQUIRE(map.insert(key(index), key(index)));
    }
  }

  // Fills `map` into a tree of two levels that a removal of its last key
  // lowers into its root leaf; returns how many keys it holds.
  std::uint64_t one_removal_from_lowering(u64_map& map) const {
    fill(map, capacity + 1);
    for (std::uint64_t index = lowering_len; index < capacity + 1; ++index) {
      REQUIRE(map.remove(key(index)).has_value());
    }
    REQUIRE(map.leaf_lengths().size() == 2);
    return lowering_len;
  }
};

// Internal nodes of 12 keys and leaves of 9 entries: four levels with a few
// thousand entries.
struct small_internal_nodes : bbtree::default_node_config {
  static constexpr std::size_t internal_page_size = 64;
};
struct wide_value {
  std::uint64_t words[12];
};
using tall_map =
    bbtree::bbtree_map<std::uint64_t, wide_value, std::less<std::uint64_t>, bbtree::global_allocator,
                       bbtree::configured<bbtree::auto_inline_keys, small_internal_nodes>>;

// The keys a scan bounded by `low` and `high` visits, in key order: forward
// from `low` until a key past `high`, or in reverse from `high` back until a
// key before `low`.
std::vector<std::uint64_t> scanned_between(const u64_map& map, std::uint64_t low, std::uint64_t high,
                                           bool reverse) {
  std::vector<std::uint64_t> visited;
  if (reverse) {
    map.scan_rev_from(high, [&](const std::uint64_t& key, const std::uint64_t&) {
      if (key < low) {
        return false;
      }
      visited.push_back(key);
      return true;
    });
    std::reverse(visited.begin(), visited.end());
  } else {
    map.scan_from(low, [&](const std::uint64_t& key, const std::uint64_t&) {
      if (key > high) {
        return false;
      }
      visited.push_back(key);
      return true;
    });
  }
  return visited;
}

}  // namespace

// Scans, both ways, between bounds that lack what every key shares, just
// outside the keys, while another thread inserts a key past each bound, in
// either order, the first shrinking the shared prefix; in a root leaf, then
// in a tree of two levels. A scan that read its starting bound as before
// every key must not start at the first entry once the shrink has put a key
// there (the Rust crate's `scans_from_outside_the_shared_prefix_race_a_shrink`).
TEST_CASE("scans from outside the shared prefix race a shrink", "[shared][interleaving]") {
  for (const std::uint64_t len : {std::uint64_t{4}, std::uint64_t{200}}) {
    interleaving_exploration{4'000}.run([len](interleaving_schedule& schedule) {
      u64_map map;
      constexpr std::uint64_t base = std::uint64_t{0xAB} << 40;
      std::vector<std::uint64_t> steady;
      for (std::uint64_t index = 0; index < len; ++index) {
        steady.push_back(base + 10 * (index + 1));
        REQUIRE(map.insert(steady.back(), index));
      }
      // Each differs from every key in the third byte, which the keys share.
      constexpr std::uint64_t below = std::uint64_t{0xAA} << 40;
      constexpr std::uint64_t above = std::uint64_t{0xAC} << 40;
      std::array<std::uint64_t, 2> outside = {std::uint64_t{0xA9} << 40, std::uint64_t{0xAD} << 40};
      if (schedule.draw(2) == 1) {
        std::swap(outside[0], outside[1]);
      }
      schedule.run({
          [&] {
            for (const std::uint64_t key : outside) {
              schedule.expect(map.insert(key, 0), "an insert of a new key found it held");
            }
          },
          [&] {
            for (const bool reverse : {false, true}) {
              schedule.expect(scanned_between(map, below, above, reverse) == steady,
                              "a scan between bounds outside what every key shares visited other than "
                              "the keys between them");
            }
          },
      });
      map.check_invariants(steady.size() + 2);
    });
  }
}

// Leaves split in the middle of a tree of four levels, and then another
// thread inserts a key that shrinks the shared prefix. Such a split holds
// neither the root nor a border node, so nothing orders its read of what
// every key shares with the shrink's write: the read is one of the racing
// reads, which ThreadSanitizer reports here if it is not marked as one. (In a
// tree of three levels every split holds the root.)
TEST_CASE("a shrink of the shared prefix follows splits that held no border node", "[shared][interleaving]") {
  interleaving_exploration{8}.run([](interleaving_schedule& schedule) {
    tall_map map;
    constexpr std::uint64_t steady = 12'000;
    constexpr std::uint64_t first_split = 5'000;
    constexpr std::uint64_t split = 40;
    for (std::uint64_t index = 0; index < steady; ++index) {
      REQUIRE(map.insert(index * 16, wide_value{}));
    }
    std::atomic<bool> leaves_split{false};
    schedule.run({
        [&] {
          for (std::uint64_t index = first_split; index < first_split + split; ++index) {
            schedule.expect(map.insert(index * 16 + 1, wide_value{}), "an insert of a new key found it held");
          }
          leaves_split.store(true, std::memory_order_relaxed);
        },
        [&] {
          // Waited for through the scheduler and a relaxed load: in no order
          // with the splits that ThreadSanitizer knows of.
          while (!leaves_split.load(std::memory_order_relaxed)) {
            bbtree::detail::interleaving::let_another_run();
          }
          schedule.expect(map.insert(std::uint64_t{1} << 50, wide_value{}),
                          "an insert of a new key found it held");
        },
    });
    map.check_invariants(steady + split + 1);
  });
}

// Lookups of keys whose inline keys tie, while another thread inserts keys
// among them and removes them again: each shifts the ties a lookup searches
// as copies, which only the version check after the search tells it. The
// root leaf holds two runs that differ in their first two bytes, so that the
// keys of each tie; the lookups read every key that is always there, whose
// value is the key.
TEST_CASE("lookups among tied keys race inserts and removals that shift them", "[shared][interleaving]") {
  interleaving_exploration{2'000}.run([](interleaving_schedule& schedule) {
    u64_map map;
    constexpr std::uint64_t run = std::uint64_t{0x1122} << 48;
    constexpr std::uint64_t other_run = std::uint64_t{0x3344} << 48;
    std::vector<std::uint64_t> steady;
    for (std::uint64_t index = 0; index < 8; ++index) {
      steady.push_back(run + 10 * (index + 1));
      REQUIRE(map.insert(steady.back(), steady.back()));
      REQUIRE(map.insert(other_run + index, 0));
    }
    // Below every steady key, between two, and above them all.
    const std::array<std::uint64_t, 4> coming = {run + 5, run + 35, run + 55, run + 95};
    schedule.run({
        [&] {
          for (const std::uint64_t key : coming) {
            schedule.expect(map.insert(key, key), "an insert of a new key found it held");
          }
          for (const std::uint64_t key : coming) {
            schedule.expect(map.remove(key).has_value(), "a removal missed a key it inserted");
          }
        },
        [&] {
          for (const std::uint64_t key : steady) {
            schedule.expect(map.get_copied(key) == key,
                            "a tied key always there was missed or read as another's");
            schedule.expect(map.contains(key), "a tied key always there was missed");
          }
        },
    });
    map.check_invariants(16);
  });
}

// Copied firsts while the tree lowers from two leaves into its root leaf: a
// first read at the root as internal must not take the leaf's bytes for
// edges, and a copy out of the leaf that merged away must not be used (the
// Rust crate's `copied_firsts_race_the_root_lowering_to_a_leaf`).
TEST_CASE("copied firsts race the root lowering to a leaf", "[shared][interleaving]") {
  const plain_shapes shapes = plain_shapes::probe();
  interleaving_exploration{4'000}.run([&](interleaving_schedule& schedule) {
    u64_map map;
    const std::uint64_t len = shapes.one_removal_from_lowering(map);
    schedule.run({
        [&] {
          schedule.expect(map.remove(plain_shapes::key(len - 1)).has_value(), "the last key was missed");
        },
        [&] {
          schedule.expect(map.first_copied() == plain_shapes::entry(0), "the first entry was missed");
          for (const std::uint64_t index : {std::uint64_t{0}, std::uint64_t{1}, len / 2, len - 3}) {
            const std::uint64_t key = plain_shapes::key(index);
            schedule.expect(map.first_copied_from(key) == plain_shapes::entry(index),
                            "a first from a steady key was another");
            schedule.expect(map.first_copied_from(key + 1) == plain_shapes::entry(index + 1),
                            "a first from past a steady key was not the next");
            schedule.expect(map.first_copied_after(key) == plain_shapes::entry(index + 1),
                            "a first after a steady key was not the next");
          }
          // The last key may be gone or not.
          for (const std::uint64_t from : {plain_shapes::key(len - 2) + 1, plain_shapes::key(len - 1)}) {
            const auto found = map.first_copied_from(from);
            schedule.expect(!found || *found == plain_shapes::entry(len - 1),
                            "a first past the steady keys was not the last key");
          }
        },
    });
    REQUIRE(map.leaf_lengths().size() == 1);
    map.check_invariants(len - 1);
  });
}

// Copied firsts while appends split the root leaf, raising the tree, and then
// the last leaf: every steady key is found from itself and from just before
// it, whether the first read its leaf before or after a split (the Rust
// crate's `copied_firsts_race_splits_of_the_last_leaf`).
TEST_CASE("copied firsts race splits of the last leaf", "[shared][interleaving]") {
  const plain_shapes shapes = plain_shapes::probe();
  interleaving_exploration{4'000}.run([&](interleaving_schedule& schedule) {
    const std::uint64_t len = shapes.capacity;
    u64_map map;
    plain_shapes::fill(map, len);
    schedule.run({
        [&] {
          for (std::uint64_t index = len; index < len + 3; ++index) {
            schedule.expect(map.insert(plain_shapes::key(index), plain_shapes::key(index)),
                            "an insert of a new key found it held");
          }
        },
        [&] {
          for (const std::uint64_t index : {std::uint64_t{0}, std::uint64_t{1}, len / 2, len - 2, len - 1}) {
            const std::uint64_t key = plain_shapes::key(index);
            schedule.expect(map.first_copied_from(key) == plain_shapes::entry(index),
                            "a first from a steady key was another");
            schedule.expect(map.first_copied_from(key - 1) == plain_shapes::entry(index),
                            "a first from just before a steady key was another");
          }
          // Past the steady keys: the first appended key, once there.
          const auto found = map.first_copied_after(plain_shapes::key(len - 1));
          schedule.expect(!found || *found == plain_shapes::entry(len),
                          "a first past the steady keys was not the first appended");
        },
    });
    REQUIRE(map.leaf_lengths().size() >= 2);
    map.check_invariants(len + 3);
  });
}

// Copied firsts from bounds that lack what every key shares, just outside the
// keys, while another thread inserts a key past each bound, the first
// shrinking the shared prefix: a first that read its bound as before every
// key must not return a key the shrink put before the bound (the Rust
// crate's `copied_firsts_from_outside_the_shared_prefix_race_a_shrink`).
TEST_CASE("copied firsts from outside the shared prefix race a shrink", "[shared][interleaving]") {
  const plain_shapes shapes = plain_shapes::probe();
  for (const std::uint64_t len : {std::uint64_t{4}, 2 * shapes.capacity}) {
    interleaving_exploration{4'000}.run([len](interleaving_schedule& schedule) {
      constexpr std::uint64_t base = std::uint64_t{0xAB} << 40;
      u64_map map;
      for (std::uint64_t index = 0; index < len; ++index) {
        REQUIRE(map.insert(base + plain_shapes::key(index), base + plain_shapes::key(index)));
      }
      const std::uint64_t first = base + plain_shapes::key(0);
      const std::uint64_t last = base + plain_shapes::key(len - 1);
      // Each differs from every key in the third byte, which the keys share.
      constexpr std::uint64_t below = std::uint64_t{0xAA} << 40;
      constexpr std::uint64_t above = std::uint64_t{0xAC} << 40;
      constexpr std::uint64_t inserted_above = std::uint64_t{0xAD} << 40;
      std::array<std::uint64_t, 2> outside = {std::uint64_t{0xA9} << 40, inserted_above};
      if (schedule.draw(2) == 1) {
        std::swap(outside[0], outside[1]);
      }
      schedule.run({
          [&] {
            for (const std::uint64_t key : outside) {
              schedule.expect(map.insert(key, key), "an insert of a new key found it held");
            }
          },
          [&] {
            schedule.expect(map.first_copied_from(below) == u64_entry(first, first),
                            "a first from below every key was not the first steady key");
            schedule.expect(map.first_copied_from(first) == u64_entry(first, first),
                            "a first from the first key was another");
            schedule.expect(map.first_copied_from(last) == u64_entry(last, last),
                            "a first from the last key was another");
            // Past every steady key: the key inserted above, once there, and
            // nothing else.
            for (const std::uint64_t from : {last + 1, above}) {
              const auto found = map.first_copied_from(from);
              schedule.expect(!found || *found == u64_entry(inserted_above, inserted_above),
                              "a first past every steady key was not the key inserted above them");
            }
          },
      });
      map.check_invariants(len + 2);
    });
  }
}

// Copied firsts from a separator's key while the key is removed and its
// successor becomes the leaf's head: a first whose bound matched the
// separator confirms the head it reads, and one that starts past the bound
// must not skip the new head, which is there throughout (the Rust crate's
// `copied_firsts_at_a_separator_race_its_removal`).
TEST_CASE("copied firsts at a separator race its removal", "[shared][interleaving]") {
  const plain_shapes shapes = plain_shapes::probe();
  interleaving_exploration{4'000}.run([&](interleaving_schedule& schedule) {
    const std::uint64_t len = 2 * shapes.capacity;
    u64_map map;
    plain_shapes::fill(map, len);
    // The second leaf's first entry is its head, the separator's key.
    const std::vector<std::size_t> leaves = map.leaf_lengths();
    REQUIRE(leaves.size() >= 2);
    REQUIRE(leaves[1] >= 3);
    const u64_entry separator = plain_shapes::entry(leaves[0]);
    const u64_entry next = plain_shapes::entry(leaves[0] + 1);
    schedule.run({
        [&] { schedule.expect(map.remove(separator.first).has_value(), "the separator's key was missed"); },
        [&] {
          schedule.expect(map.first_copied_after(separator.first) == next,
                          "a first after the separator was not its successor");
          const auto found = map.first_copied_from(separator.first);
          schedule.expect(found == separator || found == next,
                          "a first from the separator was neither it nor its successor");
          schedule.expect(map.first_copied_from(next.first) == next,
                          "a first from the successor was another");
        },
    });
    map.check_invariants(len - 1);
  });
}
