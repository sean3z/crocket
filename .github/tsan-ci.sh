#!/bin/sh
# Build and run the suite under ThreadSanitizer inside the GCC 16.2 image.
# The host has already set vm.mmap_rnd_bits=28. This script does not change it.
set -eu
echo "mmap_rnd_bits=$(cat /proc/sys/vm/mmap_rnd_bits)"
apt-get update -q
apt-get install -y -q --no-install-recommends python3
flags="-fsanitize=thread -fno-omit-frame-pointer -g"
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
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:history_size=2"
set +e
ctest --test-dir build --output-on-failure --parallel 2 \
  --output-junit /src/sanitizer-junit.xml > /src/sanitizer.log 2>&1
rc=$?
cat /src/sanitizer.log
exit "$rc"
