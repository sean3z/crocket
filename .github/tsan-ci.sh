#!/bin/sh
# Build and run the suite under ThreadSanitizer inside the GCC 16.2 image.
# The host has already set vm.mmap_rnd_bits=28. This script does not change it.
set -eu
echo "mmap_rnd_bits=$(cat /proc/sys/vm/mmap_rnd_bits)"
apt-get update -q
apt-get install -y -q --no-install-recommends python3
# PTLS_HAVE_LOG: picotls log points read a generation counter without the mutex
# that publishes it (ptls_log_point_maybe_active vs ptls_log__recalc_point).
# That is a fast path inside h2o, and with two event loops ThreadSanitizer
# aborts in h2o_http1_accept. crocket does not use the picotls log. The flag
# is only this build.
flags="-fsanitize=thread -fno-omit-frame-pointer -g -DPTLS_HAVE_LOG=0"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER=/opt/gcc-16.2/bin/gcc-16.2 \
  -DCMAKE_CXX_COMPILER=/opt/gcc-16.2/bin/g++-16.2 \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DCMAKE_C_FLAGS="$flags" \
  -DCMAKE_CXX_FLAGS="$flags" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" \
  -DCROCKET_BUILD_TESTS=ON -DCROCKET_BUILD_EXAMPLES=ON
cmake --build build
find build -name CTestTestfile.cmake -exec \
  sed -i -E 's/TIMEOUT "[0-9]+"/TIMEOUT "1200"/g' {} +
# SSL_CTX_free: each event loop drops its own reference on its own thread.
# The race TSan reports is inside libssl's refcount, which this build does
# not instrument. ctest runs from the build directory, so the path is absolute.
here=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:history_size=2:suppressions=${here}/tsan.supp"
set +e
ctest --test-dir build --output-on-failure --parallel 2 \
  --output-junit /src/sanitizer-junit.xml > /src/sanitizer.log 2>&1
rc=$?
cat /src/sanitizer.log
exit "$rc"
