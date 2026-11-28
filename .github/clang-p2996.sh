#!/usr/bin/env bash
# Build Bloomberg clang-p2996 and its libc++ into $CLANG_PREFIX when that
# prefix does not already hold the compiler. A restored cache skips the build.
# The smoke test runs either way: a stale cache must still compile ^^int.
set -euo pipefail

COMMIT=562409c7942690d59ea470762515f88f24b16e23
PREFIX=${CLANG_PREFIX:?CLANG_PREFIX is required}
SRC=${CLANG_SRC:-${RUNNER_TEMP:-/tmp}/clang-p2996-src}
BUILD=${CLANG_BUILD:-${RUNNER_TEMP:-/tmp}/clang-p2996-build}

avail=$(df -BG --output=avail / | tail -1 | tr -dc 0-9)
echo "free disk on /: ${avail}GB"
if (( avail < 25 )); then
  echo "::warning::${avail}GB free. A clang-p2996 Release build of LLVM 21 often needs 25GB or more."
fi

if [[ ! -x $PREFIX/bin/clang++ ]]; then
  echo "::group::Fetch clang-p2996 $COMMIT"
  rm -rf "$SRC" "$BUILD"
  mkdir -p "$SRC"
  git -C "$SRC" init
  git -C "$SRC" remote add origin https://github.com/bloomberg/clang-p2996.git
  export GIT_TERMINAL_PROMPT=0
  git -C "$SRC" fetch --depth 1 origin "$COMMIT"
  git -C "$SRC" checkout --detach FETCH_HEAD
  echo "::endgroup::"

  echo "::group::Configure clang and libc++"
  cmake -S "$SRC/llvm" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_C_COMPILER=gcc \
    -DCMAKE_CXX_COMPILER=g++ \
    -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi;libunwind" \
    -DLLVM_TARGETS_TO_BUILD=X86 \
    -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DLLVM_INCLUDE_DOCS=OFF \
    -DLLVM_ENABLE_BINDINGS=OFF \
    -DLLVM_ENABLE_Z3_SOLVER=OFF \
    -DLLVM_ENABLE_LIBXML2=OFF \
    -DLLVM_ENABLE_TERMINFO=OFF \
    -DLLVM_USE_LINKER=lld \
    -DLLVM_PARALLEL_LINK_JOBS=1 \
    -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
    -DCLANG_ENABLE_ARCMT=OFF \
    -DCLANG_INCLUDE_TESTS=OFF \
    -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
    -DLIBCXX_INCLUDE_TESTS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF \
    -DLIBUNWIND_INCLUDE_TESTS=OFF \
    -DLIBCXX_ENABLE_STATIC=OFF \
    -DLIBCXXABI_ENABLE_STATIC=OFF \
    -DLIBUNWIND_ENABLE_STATIC=OFF
  echo "::endgroup::"

  echo "::group::Build and install"
  cmake --build "$BUILD" --target install --parallel "$(nproc)"
  echo "::endgroup::"
  rm -rf "$SRC" "$BUILD"
  printf '%s\n' "$COMMIT" > "$PREFIX/.crocket-clang-commit"
fi

recorded=$(cat "$PREFIX/.crocket-clang-commit" 2>/dev/null || true)
if [[ "$recorded" != "$COMMIT" ]]; then
  echo "::error::cached clang at $PREFIX is commit '${recorded:-missing}', want $COMMIT"
  exit 1
fi

libcxx=$("$PREFIX/bin/clang++" -print-file-name=libc++.so)
if [[ $libcxx != /* ]]; then
  echo "::error::clang++ did not find libc++.so (got $libcxx)"
  exit 1
fi
dirname "$libcxx" > "$PREFIX/.crocket-libcxx-rpath"
echo "libc++: $libcxx"
"$PREFIX/bin/clang++" --version | head -1

echo "::group::Reflection smoke test"
smoke=${RUNNER_TEMP:-/tmp}/crocket-clang-smoke.cpp
cat > "$smoke" <<'EOF'
#include <meta>
int main() {
  constexpr auto r = ^^int;
  return std::meta::is_type(r) ? 0 : 1;
}
EOF
"$PREFIX/bin/clang++" -std=c++26 -freflection -fexpansion-statements \
  -fannotation-attributes -fparameter-reflection -stdlib=libc++ \
  -Wl,-rpath,"$(dirname "$libcxx")" "$smoke" -o "${smoke%.cpp}"
"${smoke%.cpp}"
echo "::endgroup::"
