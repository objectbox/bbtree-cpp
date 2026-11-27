// Keys in runs whose inline keys tie, for the shared map's unlatched reads
// among them (PORTING.md, P49): lookups, and copied firsts.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace bbtree_test {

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

}  // namespace bbtree_test
