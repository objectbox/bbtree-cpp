// The shared map's copied firsts (`first_copied_from`, `first_copied_after`,
// `first_copied`) against std::map's `lower_bound`, `upper_bound` and
// `begin`, and while other threads change the map (the Rust crate's
// `copied_firsts_*` tests).
#include "../support/tied_runs.hpp"

#include <bbtree/map.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <thread>
#include <utility>
#include <vector>

namespace {

using bbtree_test::tied_runs;

// The entry at `at` of `expected`, as a copied first returns it.
template <class K, class V, class Compare>
std::optional<std::pair<K, V>> entry_at(const std::map<K, V, Compare>& expected,
                                        typename std::map<K, V, Compare>::const_iterator at) {
  if (at == expected.end()) {
    return std::nullopt;
  }
  return std::pair<K, V>(at->first, at->second);
}

// The map and std::map agree on the first entry from `bound` and past it.
template <class Map, class K, class V, class Compare>
void check_firsts_around(const Map& map, const std::map<K, V, Compare>& expected, const K& bound) {
  REQUIRE(map.first_copied_from(bound) == entry_at(expected, expected.lower_bound(bound)));
  REQUIRE(map.first_copied_after(bound) == entry_at(expected, expected.upper_bound(bound)));
}

// A 16-byte key of `high` and `low`, big-endian.
std::array<std::uint8_t, 16> bytes_of(std::uint64_t high, std::uint64_t low) {
  std::array<std::uint8_t, 16> key{};
  for (std::size_t at = 0; at < 8; ++at) {
    key[at] = static_cast<std::uint8_t>(high >> (56 - 8 * at));
    key[8 + at] = static_cast<std::uint8_t>(low >> (56 - 8 * at));
  }
  return key;
}

// A trivially copyable key with an `inline_key` of its own, whose order the
// library doesn't know to be its bytes': copied firsts take the latched way.
struct pair_key {
  std::uint32_t high;
  std::uint32_t low;
  auto operator<=>(const pair_key&) const = default;
};

}  // namespace

template <>
struct bbtree::inline_key<pair_key> {
  static bbtree::inline_word at(const pair_key& key, std::size_t offset) noexcept {
    const std::uint64_t bytes = std::uint64_t{key.high} << 32 | key.low;
    return offset < 8 ? bytes << (8 * offset) : 0;
  }
};

TEST_CASE("copied firsts match std::map's bounds, on keys held and between them", "[shared]") {
  std::mt19937_64 rng(113);
  bbtree::bbtree_map<std::uint64_t, std::uint64_t> map;
  std::map<std::uint64_t, std::uint64_t> expected;
  std::vector<std::uint64_t> numbers;
  for (int i = 0; i < 20'000; ++i) {
    numbers.push_back(rng() % (1 << 20));
    map.insert_or_assign(numbers.back(), numbers.back() * 3);
    expected.insert_or_assign(numbers.back(), numbers.back() * 3);
  }
  // Half the bounds are keys the map holds: heads, separators and ties.
  for (int i = 0; i < 3'000; ++i) {
    const std::uint64_t bound = rng() % 2 == 0 ? numbers[rng() % numbers.size()] : rng() % (1 << 20);
    check_firsts_around(map, expected, bound);
  }
  CHECK(map.first_copied() == entry_at(expected, expected.begin()));
  CHECK(map.first_copied_from(std::uint64_t{1} << 20) == std::nullopt);
  map.check_invariants(expected.size());
}

TEST_CASE("copied firsts of an empty map and of a root leaf", "[shared]") {
  bbtree::bbtree_map<std::uint64_t, std::uint64_t> map;
  CHECK(map.first_copied() == std::nullopt);
  CHECK(map.first_copied_from(0) == std::nullopt);
  CHECK(map.first_copied_after(0) == std::nullopt);
  for (const std::uint64_t key : {std::uint64_t{5}, std::uint64_t{1}, std::uint64_t{3}}) {
    map.insert(key, key);
  }
  using entry = std::pair<std::uint64_t, std::uint64_t>;
  CHECK(map.first_copied() == entry(1, 1));
  CHECK(map.first_copied_from(0) == entry(1, 1));
  CHECK(map.first_copied_from(2) == entry(3, 3));
  CHECK(map.first_copied_from(3) == entry(3, 3));
  CHECK(map.first_copied_after(3) == entry(5, 5));
  CHECK(map.first_copied_from(6) == std::nullopt);
  CHECK(map.first_copied_after(5) == std::nullopt);
}

TEST_CASE("copied firsts of 16-byte keys match std::map's bounds", "[shared]") {
  std::mt19937_64 rng(117);
  bbtree::bbtree_map<std::array<std::uint8_t, 16>, std::uint32_t> map;
  std::map<std::array<std::uint8_t, 16>, std::uint32_t> expected;
  for (std::uint32_t index = 0; index < 5'000; ++index) {
    const std::uint64_t number = rng() % (1 << 30);
    map.insert_or_assign(bytes_of(number, number % 7), index);
    expected.insert_or_assign(bytes_of(number, number % 7), index);
  }
  for (int i = 0; i < 500; ++i) {
    const auto start = bytes_of(rng() % (1 << 30), 0);
    REQUIRE(map.first_copied_from(start) == entry_at(expected, expected.lower_bound(start)));
  }
  auto at = expected.begin();
  for (int i = 0; i < 300; ++i, ++at) {
    REQUIRE(map.first_copied_from(at->first) == entry_at(expected, at));
    REQUIRE(map.first_copied_after(at->first) == entry_at(expected, std::next(at)));
  }
}

TEST_CASE("copied firsts settle long runs of tied keys", "[shared]") {
  // Every leaf holds several runs and no prefix past them, so its keys tie
  // in runs of 20: the first entry is found among them on copies.
  auto check = [](auto key_of) {
    using key_type = decltype(key_of(0, 0));
    std::mt19937_64 rng(127);
    bbtree::bbtree_map<key_type, std::uint64_t> map;
    std::map<key_type, std::uint64_t> expected;
    for (std::uint64_t run = 0; run < 256; ++run) {
      for (std::uint64_t number = 0; number < tied_runs::numbers; ++number) {
        if (tied_runs::is_key(number)) {
          map.insert(key_of(run, number), run << 8 | number);
          expected.insert_or_assign(key_of(run, number), run << 8 | number);
        }
      }
    }
    for (int i = 0; i < 5'000; ++i) {
      const key_type bound = key_of(rng() % 256, rng() % tied_runs::numbers);
      REQUIRE(map.first_copied_from(bound) == entry_at(expected, expected.lower_bound(bound)));
      REQUIRE(map.first_copied_after(bound) == entry_at(expected, expected.upper_bound(bound)));
    }
  };
  SECTION("16-byte keys") { check(&tied_runs::bytes_key); }
  SECTION("integers") { check(&tied_runs::integer_key); }
}

TEST_CASE("copied firsts of keys that don't order by their own bytes go the latched way", "[shared]") {
  std::mt19937_64 rng(131);
  bbtree::bbtree_map<pair_key, std::uint64_t> map;
  std::map<pair_key, std::uint64_t> expected;
  for (std::uint64_t i = 0; i < 5'000; ++i) {
    const pair_key key{static_cast<std::uint32_t>(rng() % 100), static_cast<std::uint32_t>(rng() % 1'000)};
    map.insert_or_assign(key, i);
    expected.insert_or_assign(key, i);
  }
  for (int i = 0; i < 1'000; ++i) {
    check_firsts_around(
        map, expected,
        pair_key{static_cast<std::uint32_t>(rng() % 101), static_cast<std::uint32_t>(rng() % 1'001)});
  }
  CHECK(map.first_copied() == entry_at(expected, expected.begin()));
}

TEST_CASE("copied firsts take queries of another type through a transparent comparator", "[shared]") {
  // A query that is not the key goes the latched way, as `get_copied`'s does.
  bbtree::bbtree_map<std::uint64_t, std::uint64_t, std::less<>> map;
  std::map<std::uint64_t, std::uint64_t, std::less<>> expected;
  for (std::uint64_t key = 10; key < 10'000; key += 10) {
    map.insert(key, key);
    expected.insert_or_assign(key, key);
  }
  for (std::uint32_t bound = 0; bound < 10'010; bound += 7) {
    REQUIRE(map.first_copied_from(bound) == entry_at(expected, expected.lower_bound(bound)));
    REQUIRE(map.first_copied_after(bound) == entry_at(expected, expected.upper_bound(bound)));
  }
}

TEST_CASE("copied firsts hold while others insert and remove", "[shared]") {
  constexpr std::uint64_t steady = 30'000;
  bbtree::bbtree_map<std::uint64_t, std::uint64_t> map;
  // Even keys stay for the whole test, with half their key as their value;
  // odd ones come and go, with their key as their value.
  for (std::uint64_t number = 0; number < steady; ++number) {
    map.insert(number * 2, number);
  }
  std::atomic<int> writers_left{3};
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(900 + static_cast<std::uint64_t>(t));
      for (int round = 0; round < 40'000; ++round) {
        const std::uint64_t key = rng() % steady * 2 + 1;
        if (rng() % 2 == 0) {
          map.insert(key, key);
        } else {
          map.remove(key);
        }
      }
      writers_left.fetch_sub(1);
    });
  }
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(1000 + static_cast<std::uint64_t>(t));
      while (writers_left.load() > 0) {
        const std::uint64_t start = rng() % (steady * 2);
        const std::uint64_t first_even = (start + 1) / 2 * 2;
        const bool past = rng() % 2 == 0;
        const auto found = past ? map.first_copied_after(start) : map.first_copied_from(start);
        // At or past the bound, never past the first steady key after it,
        // and the key's own value.
        const std::uint64_t first_steady = past && start % 2 == 0 ? start + 2 : first_even;
        if (first_steady < steady * 2 &&
            (!found || found->first < start + (past ? 1 : 0) || found->first > first_steady ||
             found->second != (found->first % 2 == 0 ? found->first / 2 : found->first))) {
          wrong.fetch_add(1);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(wrong.load() == 0);
  std::size_t length = 0;
  map.scan([&](const std::uint64_t&, const std::uint64_t&) {
    ++length;
    return true;
  });
  map.check_invariants(length);
}
