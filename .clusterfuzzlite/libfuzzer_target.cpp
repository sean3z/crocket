// libFuzzer entry point for one of crocket's fuzz targets (tests/fuzz).
//
// The targets are functions registered by name with crocket's own driver
// (tests/fuzz/fuzz.cpp). This file is built once per target with
// CROCKET_LIBFUZZER_TARGET set to its name, and hands every input libFuzzer
// produces to that target. The target's setup runs once before the first
// input and its teardown once at exit, as with ./dev fuzz.

#include "fuzz.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

#ifndef CROCKET_LIBFUZZER_TARGET
#error "CROCKET_LIBFUZZER_TARGET must name a target, for example json"
#endif

namespace fuzz {

// Defined by the driver (tests/fuzz/fuzz.cpp), which libFuzzer replaces.
std::vector<Target>& targets() {
  static std::vector<Target> all;
  return all;
}

// Called by a target when one of its invariants breaks.
[[noreturn]] void fail(std::string_view what) {
  std::fprintf(stderr, "\ncrocket_fuzz: " CROCKET_LIBFUZZER_TARGET ": invariant broken: %.*s\n", int(what.size()),
               what.data());
  std::fflush(stderr);
  std::abort();
}

}  // namespace fuzz

namespace {

const fuzz::Target* g_target = nullptr;

void teardown() {
  if (g_target->teardown) g_target->teardown();
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
  for (const auto& t : fuzz::targets())
    if (t.name == CROCKET_LIBFUZZER_TARGET) g_target = &t;
  if (!g_target) {
    std::fprintf(stderr, "crocket_fuzz: no target named " CROCKET_LIBFUZZER_TARGET "\n");
    std::abort();
  }
  if (g_target->setup) g_target->setup();
  std::atexit(teardown);
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  g_target->run(std::string_view(reinterpret_cast<const char*>(data), size));
  return 0;
}
