// GCC to libFuzzer coverage bridge.
//
// libFuzzer gets coverage from clang's inline 8-bit counters, and it exits
// when it sees GCC's -fsanitize-coverage=trace-pc callbacks ("trace-pc is no
// longer supported by libFuzzer"). This file takes over GCC's
// __sanitizer_cov_trace_pc (linked with -Wl,--wrap=__sanitizer_cov_trace_pc)
// and counts each basic block in an array placed in the
// __libfuzzer_extra_counters section. libFuzzer reads that section as
// coverage, clears it before every input, and treats a changed counter as a
// new feature, so GCC-built code stays coverage-guided.
//
// A block's counter is picked by hashing its address, so two blocks can share
// one counter. That loses a little precision and needs no shared state, which
// matters because targets such as h2 run crocket on several threads.

#include <cstdint>

namespace {

constexpr std::uintptr_t kCounters = std::uintptr_t{1} << 17;

[[gnu::section("__libfuzzer_extra_counters")]] std::uint8_t counters[kCounters];

}  // namespace

extern "C" [[gnu::no_sanitize_coverage, gnu::no_sanitize_address]] void __wrap___sanitizer_cov_trace_pc() {
  const auto pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
  const auto index = static_cast<std::uintptr_t>((pc >> 2) * 0x9E3779B97F4A7C15ull >> (64 - 17));
  std::uint8_t& c = counters[index];
  if (c != 255) ++c;  // a race between threads can lose a count; coverage only needs non-zero
}
