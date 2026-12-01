#!/usr/bin/env bash
# Builds Arrow C++ (IPC only) into server/.deps/arrow-install with chargewire's
# build-arrow.sh. `build-deps.sh arrow` runs it.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="${HARDCHARGER_DEPS_DIR:-$HERE/.deps}"
if [ "$(uname)" = Linux ]; then
  # Arrow's bundled uriparser calls reallocarray when CMake finds it. glibc 2.28 (the
  # portable build's) has it but declares it only under _GNU_SOURCE (2.29 moved it to
  # _DEFAULT_SOURCE, which is all uriparser asks for), and gcc 14 refuses the implicit
  # declaration. Arrow's C code (uriparser, lz4, zstd) is built with _GNU_SOURCE, as g++
  # builds all C++ anyway.
  export CFLAGS="${CFLAGS:-} -D_GNU_SOURCE"
fi
if [ -n "${HARDCHARGER_ANDROID_ABI:-}" ]; then
  # Arrow includes visibility.h (and tz.h) before tz.cpp defines BUILD_TZ_LIB.
  # Android needs that define for the tzdb forward declaration and friend access.
  # The NDK can initialize CMAKE_CXX_FLAGS before CMake reads CXXFLAGS on a clean
  # configure. Apply this as a compile definition in the Android toolchain instead.
  export HARDCHARGER_ANDROID_ARROW=ON
fi
# HARDCHARGER_CPU_TARGET (server/scripts/cpu-target.sh): optimized keeps Arrow's default SIMD
# level (SSE4.2 on x86_64), baseline builds for any x86-64 CPU. Always passed explicitly, so a
# reused build directory never keeps the other target's setting.
CPU_TARGET=$("$HERE/scripts/cpu-target.sh")
SIMD_LEVEL=DEFAULT
[ "$CPU_TARGET" != baseline ] || SIMD_LEVEL=NONE
# Clang 18 crashes when instrumenting Arrow's runtime SVE bit-packing kernels.
if [[ "$(uname -m)" == aarch64 && "${CXXFLAGS:-}" == *-fsanitize=thread* ]]; then
  export CMAKE_TOOLCHAIN_FILE="$HERE/scripts/arrow-arm64-tsan.cmake"
fi
BUILD_ARROW="$HERE/../third_party/chargewire/cpp/scripts/build-arrow.sh"
# Downloads that retry (server/scripts/download.sh): the Arrow source (cloned here as
# build-arrow.sh would, which then uses it), and the archives Arrow's bundled build fetches
# for this configuration, handed to it as local files through Arrow's ARROW_<NAME>_URL
# variables. Arrow's own download retries only connection errors, never an HTTP error
# status (GitHub's release assets answer 618 for a few seconds now and then). Arrow still
# checks each archive against the SHA-256 in its versions.txt; so does the download here.
source "$HERE/scripts/download.sh"
ARROW_TAG=$(sed -n 's/^ARROW_TAG=//p' "$BUILD_ARROW")
[ -n "$ARROW_TAG" ] || { echo "deps-arrow.sh: no ARROW_TAG= in $BUILD_ARROW" >&2; exit 1; }
if [ ! -d "$DEPS/arrow/.git" ]; then
  mkdir -p "$DEPS"
  hardcharger_retry git clone --quiet --depth 1 --branch "$ARROW_TAG" https://github.com/apache/arrow.git "$DEPS/arrow"
fi
versions="$DEPS/arrow/cpp/thirdparty/versions.txt"
# What -DARROW_DEPENDENCY_SOURCE=BUNDLED downloads for build-arrow.sh's options (IPC, ZSTD, LZ4).
for dep in LZ4 URIPARSER XSIMD ZSTD; do
  version=$(sed -n "s/^ARROW_${dep}_BUILD_VERSION=//p" "$versions")
  sha256=$(sed -n "s/^ARROW_${dep}_BUILD_SHA256_CHECKSUM=//p" "$versions")
  # "ARROW_LZ4_URL lz4-${ARROW_LZ4_BUILD_VERSION}.tar.gz https://github.com/..."
  entry=$(sed -n "s/^ *\"ARROW_${dep}_URL \([^ ]*\) \(https:[^\"]*\)\"$/\1 \2/p" "$versions")
  entry="${entry//\$\{ARROW_${dep}_BUILD_VERSION\}/$version}"
  name="${entry%% *}" url="${entry#* }"
  if [ -z "$version" ] || [ -z "$sha256" ] || [ -z "$name" ] || [ "$url" = "$entry" ]; then
    echo "deps-arrow.sh: no ARROW_${dep}_* version, checksum or URL in $versions" >&2; exit 1
  fi
  file="$DEPS/arrow-downloads/$name"
  mkdir -p "$DEPS/arrow-downloads"
  hardcharger_download "$url" "$file" "$sha256"
  # Windows (Git Bash): CMake needs a Windows path.
  if command -v cygpath >/dev/null 2>&1; then file=$(cygpath -m "$file"); fi
  export "ARROW_${dep}_URL=$file"
done
CHARGEWIRE_ARROW_SIMD_LEVEL="$SIMD_LEVEL" CHARGEWIRE_DEPS_DIR="$DEPS" "$BUILD_ARROW"
# CMake installs libraries into lib64 on RPM-based systems; the server's CMake uses lib.
if [ -d "$DEPS/arrow-install/lib64" ] && [ ! -e "$DEPS/arrow-install/lib" ]; then
  ln -s lib64 "$DEPS/arrow-install/lib"
fi
# What the server's CMake reads to know which CPUs this Arrow runs on (cpu-target.sh).
mkdir -p "$DEPS/arrow-install/share"
echo "$CPU_TARGET" > "$DEPS/arrow-install/share/hardcharger-cpu-target"
