#!/bin/bash -eu
# ClusterFuzzLite build script: builds one libFuzzer binary per fuzz target in
# tests/fuzz, named fuzz_<target>, with its seed corpus and dictionary.
#
# crocket needs GCC 16.2 with -std=c++26 -freflection, which ClusterFuzzLite's
# clang cannot compile. GCC 16.2 comes from crocket's toolchain image (see the
# Dockerfile) and has no -fsanitize=fuzzer, so the targets are compiled by GCC
# with AddressSanitizer and -fsanitize-coverage=trace-pc, and linked
# with libFuzzer's runtime from the builder. gcc_coverage.cpp turns GCC's
# coverage callbacks into counters libFuzzer understands.

cd "$SRC/crocket"
here=.clusterfuzzlite
gcc_bin=/opt/gcc-16.2/bin

if [ "${SANITIZER:-address}" != "address" ]; then
  echo "build.sh: only the address sanitizer is supported (SANITIZER=${SANITIZER:-})" >&2
  exit 1
fi
sanitizer_flags="-fsanitize=address -fno-omit-frame-pointer"
coverage_flags="-fsanitize-coverage=trace-pc"

# CMake links its compiler checks with these flags too, and GCC leaves the
# coverage callbacks to the fuzzer runtime, so the bridge is linked in early.
"$gcc_bin/g++-16.2" -std=c++20 -O2 -g $sanitizer_flags -c "$here/gcc_coverage.cpp" -o "$WORK/gcc_coverage.o"
bridge_link="$WORK/gcc_coverage.o -Wl,--wrap=__sanitizer_cov_trace_pc -fsanitize=address -static-libstdc++ -static-libgcc"

cmake -S . -B "$WORK/crocket" -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER="$gcc_bin/gcc-16.2" \
  -DCMAKE_CXX_COMPILER="$gcc_bin/g++-16.2" \
  -DCMAKE_C_FLAGS="$sanitizer_flags $coverage_flags" \
  -DCMAKE_CXX_FLAGS="$sanitizer_flags $coverage_flags" \
  -DCMAKE_EXE_LINKER_FLAGS="$bridge_link" \
  -DCROCKET_FUZZ_COVERAGE=ON \
  -DCROCKET_BUILD_EXAMPLES=OFF \
  -DCROCKET_PG=OFF
# Only the target objects are needed; crocket's own driver (fuzz.cpp) is not
# linked, because libFuzzer replaces it.
ninja -C "$WORK/crocket" libcrocket.a libcrocket_auth.a libcrocket_client.a \
  tests/CMakeFiles/crocket_fuzz.dir/fuzz/targets.cpp.o tests/CMakeFiles/crocket_fuzz.dir/fuzz/h2.cpp.o

objects="$WORK/crocket/tests/CMakeFiles/crocket_fuzz.dir"
libfuzzer="${LIB_FUZZING_ENGINE_DEPRECATED:-$(echo /usr/local/lib/clang/*/lib/x86_64-unknown-linux-gnu/libclang_rt.fuzzer.a)}"

# h2o-evloop uses OpenSSL for TLS and HTTP/2, and crocket::auth is linked for jwt.
libs=("$WORK/crocket/libcrocket.a" "$WORK/crocket/_deps/h2o-build/libh2o-evloop.a" -lz)
if [ -f "$WORK/crocket/libcrocket_auth.a" ]; then
  libs+=("$WORK/crocket/libcrocket_auth.a" "$WORK/crocket/libcrocket_client.a")
fi
libs+=(-lssl -lcrypto)

# h2 and jwt are left out of the pull-request run. The h2 target checks that
# its server answers a health request, which failed now and then on a loaded
# machine without an input that reproduces it. The jwt target reports "the
# verifier echoed the token" for inputs that are part of its fixed error
# message, such as "d bearer" in "invalid bearer token". ./dev fuzz still runs
# both.
targets="json json_typed proto query route request"

for target in $targets; do
  "$gcc_bin/g++-16.2" -std=c++26 -freflection -O2 -g $sanitizer_flags -Itests/fuzz \
    -DCROCKET_LIBFUZZER_TARGET="\"$target\"" -c "$here/libfuzzer_target.cpp" -o "$WORK/libfuzzer_target_$target.o"

  "$gcc_bin/g++-16.2" -fsanitize=address -static-libstdc++ -static-libgcc \
    "$WORK/libfuzzer_target_$target.o" "$objects/fuzz/targets.cpp.o" "$objects/fuzz/h2.cpp.o" \
    "$WORK/gcc_coverage.o" \
    "$WORK/crocket/libcrocket.a" "$WORK/crocket/_deps/h2o-build/libh2o-evloop.a" \
    "${libs[@]}" \
    "$libfuzzer" -Wl,--wrap=__sanitizer_cov_trace_pc \
    -o "$OUT/fuzz_$target" -lpthread

  if [ -d "tests/fuzz/corpus/$target" ]; then
    (cd "tests/fuzz/corpus/$target" && zip -q -r "$OUT/fuzz_${target}_seed_corpus.zip" .)
  fi
  if [ -f "$here/fuzz_$target.dict" ]; then
    cp "$here/fuzz_$target.dict" "$OUT/"
  fi
done
