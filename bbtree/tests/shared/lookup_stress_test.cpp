// The shared map's lookups and in-place updates from many threads: readers
// must only ever see values their keys could hold (the Rust crate's threads
// tests; Shuttle's place is taken by these stress runs under TSan, P1).
#include <bbtree/map.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

// A value encodes its key in its low 32 bits and a version above them.
constexpr std::uint64_t value_of(std::uint64_t key, std::uint64_t version) { return key | (version << 32); }

}  // namespace

TEST_CASE("readers see only values their keys held, while updates run", "[shared]") {
  constexpr std::uint64_t key_count = 50'000;
  bbtree::bbtree_map<std::uint64_t, std::uint64_t> map;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> entries;
  for (std::uint64_t key = 0; key < key_count; ++key) {
    entries.emplace_back(key * 2, value_of(key * 2, 0));
  }
  map.extend(entries.begin(), entries.end());
  map.check_invariants(key_count);

  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> mismatches{0};
  std::vector<std::thread> threads;
  for (int reader = 0; reader < 4; ++reader) {
    threads.emplace_back([&, reader] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(reader));
      while (!stop.load(std::memory_order_relaxed)) {
        const std::uint64_t key = rng() % (key_count * 2);
        const auto copied = map.get_copied(key);
        const auto read = map.read(
            key, [](const std::uint64_t& k, const std::uint64_t& v) { return (v & 0xffffffff) == k; });
        const bool present = key % 2 == 0;
        if (copied.has_value() != present || read.has_value() != present || map.contains(key) != present) {
          mismatches.fetch_add(1);
        }
        if (copied && (*copied & 0xffffffff) != key) {
          mismatches.fetch_add(1);
        }
        if (read && !*read) {
          mismatches.fetch_add(1);
        }
      }
    });
  }
  for (int writer = 0; writer < 2; ++writer) {
    threads.emplace_back([&, writer] {
      std::mt19937_64 rng(100 + static_cast<std::uint64_t>(writer));
      for (int round = 0; round < 200'000; ++round) {
        const std::uint64_t key = rng() % key_count * 2;
        map.update(key, [](const std::uint64_t& k, std::uint64_t& v) { v = value_of(k, (v >> 32) + 1); });
      }
    });
  }
  threads[4].join();
  threads[5].join();
  stop.store(true);
  for (int reader = 0; reader < 4; ++reader) {
    threads[static_cast<std::size_t>(reader)].join();
  }
  CHECK(mismatches.load() == 0);
  map.check_invariants(key_count);
}

TEST_CASE("string keys read latched where the leaf can't settle them", "[shared]") {
  bbtree::bbtree_map<std::string, std::uint64_t, std::less<>> map;
  std::vector<std::pair<std::string, std::uint64_t>> entries;
  for (std::uint64_t i = 0; i < 20'000; ++i) {
    entries.emplace_back("/data/" + std::to_string(i % 13) + "/" + std::to_string(i), i);
  }
  map.extend(entries.begin(), entries.end());
  std::vector<std::thread> threads;
  std::atomic<int> mismatches{0};
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t));
      for (int round = 0; round < 50'000; ++round) {
        const std::uint64_t i = rng() % 25'000;
        const std::string key = "/data/" + std::to_string(i % 13) + "/" + std::to_string(i);
        const auto value = map.get_copied(std::string_view(key));
        if (value.has_value() != (i < 20'000) || (value && *value != i)) {
          mismatches.fetch_add(1);
        }
        if (t % 2 == 0) {
          map.update(key, [](const std::string&, std::uint64_t&) {});
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(mismatches.load() == 0);
  map.check_invariants(20'000);
}

namespace {

// Distinct short keys whose 8-byte windows tie: a number and 0 to 3 zero
// bytes, so "12" and "1\0" share a window and differ in length; under a
// shared prefix, most end within a leaf's window and some don't.
std::string short_key(std::uint64_t i) { return "p" + std::to_string(i) + std::string(i % 4, '\0'); }

}  // namespace

TEST_CASE("short string keys copied unlatched match std::map, misses included", "[shared]") {
  bbtree::bbtree_map<std::string, std::uint64_t, std::less<>> map;
  std::map<std::string, std::uint64_t> expected;
  for (std::uint64_t i = 0; i < 6'000; i += 2) {
    map.insert(short_key(i), i);
    expected.insert_or_assign(short_key(i), i);
  }
  for (std::uint64_t i = 0; i < 6'000; ++i) {
    const std::string key = short_key(i);
    const auto found = expected.find(key);
    const auto copied = map.get_copied(std::string_view(key));
    REQUIRE(copied.has_value() == (found != expected.end()));
    REQUIRE(map.contains(std::string_view(key)) == (found != expected.end()));
    if (copied) {
      REQUIRE(*copied == found->second);
    }
    // A key one zero byte longer ties in its window and differs in length.
    const std::string longer = key + std::string(1, '\0');
    REQUIRE(map.get_copied(std::string_view(longer)).has_value() == expected.contains(longer));
    REQUIRE(map.contains(std::string_view(longer)) == expected.contains(longer));
  }
}

TEST_CASE("string keys at the hash tag's cap read latched, not by their length", "[shared]") {
  // A tag is a key's length up to the cap, so keys of the cap's length and
  // longer share one tag: a query of the cap's length must not be settled by
  // it. The keys share all but their last few bytes, which a leaf's window
  // then covers, and their lengths run across the cap; their windows are
  // distinct, and a query one zero byte shorter or longer ties with a key's.
  const std::vector<std::uint8_t> beyond_any_cap(300);
  const std::size_t cap = bbtree::inline_key<std::span<const std::uint8_t>>::hash_tag(beyond_any_cap);
  const std::string shared(cap - sizeof(bbtree::inline_word), 'x');
  const auto key_of = [&](std::uint64_t i) {
    return shared + "p" + std::to_string(i) + std::string(i % 8, '\0');
  };
  bbtree::bbtree_map<std::string, std::uint64_t, std::less<>> map;
  std::map<std::string, std::uint64_t> expected;
  for (std::uint64_t i = 0; i < 4'000; i += 2) {
    map.insert(key_of(i), i);
    expected.insert_or_assign(key_of(i), i);
  }
  std::size_t at_cap = 0;
  for (std::uint64_t i = 0; i < 4'000; ++i) {
    const std::string key = key_of(i);
    std::vector<std::string> queries{key, key + std::string(1, '\0')};
    if (key.back() == '\0') {
      queries.push_back(key.substr(0, key.size() - 1));
    }
    for (const std::string& query : queries) {
      at_cap += query.size() == cap ? 1U : 0U;
      const auto found = expected.find(query);
      const auto copied = map.get_copied(std::string_view(query));
      REQUIRE(copied.has_value() == (found != expected.end()));
      REQUIRE(map.contains(std::string_view(query)) == (found != expected.end()));
      if (copied) {
        REQUIRE(*copied == found->second);
      }
    }
  }
  CHECK(at_cap > 100);
}

TEST_CASE("short string keys copied unlatched while writers change their leaves", "[shared]") {
  bbtree::bbtree_map<std::string, std::uint64_t, std::less<>> map;
  constexpr std::uint64_t keys = 4'000;
  for (std::uint64_t i = 0; i < keys; ++i) {
    map.insert(short_key(i), value_of(i, 0));
  }
  std::atomic<bool> done{false};
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  // Writers: odd keys come and go, which splits and merges leaves; even keys
  // get new versions in place.
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 100);
      for (std::uint64_t round = 1; round < 40'000; ++round) {
        const std::uint64_t i = rng() % keys;
        if (i % 2 == 1) {
          if (rng() % 2 == 0) {
            map.remove(short_key(i));
          } else {
            map.insert(short_key(i), value_of(i, round));
          }
        } else {
          map.update(short_key(i),
                     [&](const std::string&, std::uint64_t& value) { value = value_of(i, round); });
        }
      }
      done.store(true);
    });
  }
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t));
      while (!done.load()) {
        const std::uint64_t i = rng() % keys;
        const auto value = map.get_copied(std::string_view(short_key(i)));
        // Even keys are always there; any value read is its own key's.
        if ((i % 2 == 0 && (!value || !map.contains(std::string_view(short_key(i))))) ||
            (value && (*value & 0xffffffffu) != i)) {
          wrong.fetch_add(1);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(wrong.load() == 0);
}

namespace {

// Keys in runs whose inline keys tie: runs of keys that share their leading
// bytes and differ only past them, so that a leaf holds several runs and the
// keys of each tie (the Rust crate's test of copied firsts). In a run,
// numbers 10 to 200 in steps of 10 are its keys; the other numbers up to 219
// fall below its first key, between two, or past its last.
struct tied_runs {
  static constexpr std::uint64_t numbers = 220;
  static bool is_key(std::uint64_t number) { return number % 10 == 0 && number >= 10 && number <= 200; }

  // 16 bytes: the run's first, as in the Rust crate's test, and the number's
  // big-endian bytes last.
  static std::array<std::uint8_t, 16> bytes_key(std::uint64_t run, std::uint64_t number) {
    std::array<std::uint8_t, 16> key;
    key.fill(0xAA);
    key[0] = static_cast<std::uint8_t>(run);
    for (std::size_t at = 0; at < 8; ++at) {
      key[8 + at] = static_cast<std::uint8_t>(number >> (56 - 8 * at));
    }
    return key;
  }

  // An integer: 32 scrambled bits of the run's above the number.
  static std::uint64_t integer_key(std::uint64_t run, std::uint64_t number) {
    return (run * 0x9E3779B9U & 0xFFFFFFFFU) << 32 | number;
  }
};

}  // namespace

TEST_CASE("keys whose inline keys tie in long runs copied unlatched match std::map", "[shared]") {
  auto check = [](auto key_of) {
    using key_type = decltype(key_of(0, 0));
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
    for (std::uint64_t run = 0; run < 256; ++run) {
      for (std::uint64_t number = 0; number < tied_runs::numbers; ++number) {
        const key_type key = key_of(run, number);
        const auto found = expected.find(key);
        const auto copied = map.get_copied(key);
        REQUIRE(copied.has_value() == (found != expected.end()));
        REQUIRE(map.contains(key) == (found != expected.end()));
        if (copied) {
          REQUIRE(*copied == found->second);
        }
      }
    }
  };
  SECTION("16-byte keys") { check(&tied_runs::bytes_key); }
  SECTION("integers") { check(&tied_runs::integer_key); }
}

TEST_CASE("tied keys copied unlatched while writers insert and remove among them", "[shared]") {
  bbtree::bbtree_map<std::array<std::uint8_t, 16>, std::uint64_t> map;
  constexpr std::uint64_t runs = 64;
  // Every 20th number of a run is always there, its value changed in place;
  // the others come and go, so that runs grow, shrink and split across
  // leaves. A value is its key's id in its low 32 bits.
  const auto id = [](std::uint64_t run, std::uint64_t number) { return run * tied_runs::numbers + number; };
  const auto steady = [](std::uint64_t number) { return number % 20 == 0; };
  for (std::uint64_t run = 0; run < runs; ++run) {
    for (std::uint64_t number = 0; number < tied_runs::numbers; ++number) {
      if (steady(number) || tied_runs::is_key(number)) {
        map.insert(tied_runs::bytes_key(run, number), value_of(id(run, number), 0));
      }
    }
  }
  std::atomic<int> writers_left{2};
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 100);
      for (std::uint64_t round = 1; round < 40'000; ++round) {
        const std::uint64_t run = rng() % runs;
        const std::uint64_t number = rng() % tied_runs::numbers;
        const auto key = tied_runs::bytes_key(run, number);
        if (steady(number)) {
          map.update(key,
                     [&](const auto&, std::uint64_t& value) { value = value_of(id(run, number), round); });
        } else if (rng() % 2 == 0) {
          map.remove(key);
        } else {
          map.insert(key, value_of(id(run, number), round));
        }
      }
      writers_left.fetch_sub(1);
    });
  }
  for (int t = 0; t < 3; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(t));
      while (writers_left.load() > 0) {
        const std::uint64_t run = rng() % runs;
        const std::uint64_t number = rng() % tied_runs::numbers;
        const auto key = tied_runs::bytes_key(run, number);
        const auto value = map.get_copied(key);
        // Steady keys are always there; any value read is its own key's.
        if ((steady(number) && (!value || !map.contains(key))) ||
            (value && (*value & 0xFFFFFFFFU) != id(run, number))) {
          wrong.fetch_add(1);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(wrong.load() == 0);
}
