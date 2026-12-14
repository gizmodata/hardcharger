#!/usr/bin/env bash
# Build a local developer TSan fixture from source. CI installs the published linux-arm64-tsan SDK.
set -euo pipefail
[[ "${CXXFLAGS:-}" == *-fsanitize=thread* ]] \
  || { echo "build-tsan-duckdb.sh requires -fsanitize=thread in CXXFLAGS" >&2; exit 2; }
[ "${1:-}" = duckdb ] && [ "$#" -eq 1 ] \
  || { echo "usage: build-tsan-duckdb.sh duckdb" >&2; exit 2; }
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export CHARGEWIRE_DEPS_DIR="${HARDCHARGER_DEPS_DIR:-$HERE/.deps}"
# The instrumented OpenSSL (deps-openssl.sh with the TSan flags), when it is there: libpq,
# libcurl and DuckDB's httpfs link it statically, so no uninstrumented libcrypto is loaded.
ssl_flags=()
if [ -f "$CHARGEWIRE_DEPS_DIR/openssl-install/lib/libcrypto.a" ]; then
  export OPENSSL_ROOT_DIR="$CHARGEWIRE_DEPS_DIR/openssl-install"
  ssl_flags=(-DOPENSSL_ROOT_DIR="$OPENSSL_ROOT_DIR" -DOPENSSL_USE_STATIC_LIBS=TRUE)
fi
# First use the standard recipe for checkout, patches, installed internal headers and
# loader files. Reconfiguring that same build reuses the instrumented engine objects.
"$HERE/scripts/build-deps.sh" duckdb
"$HERE/scripts/build-extension-deps.sh"
export CMAKE_PREFIX_PATH="$CHARGEWIRE_DEPS_DIR/roaring-install:$CHARGEWIRE_DEPS_DIR/libpq-install:$CHARGEWIRE_DEPS_DIR/curl-install${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
BUILD="$CHARGEWIRE_DEPS_DIR/hardcharger-engine/duckdb-build"
# Without jemalloc: its fork handler takes every arena and bin lock at once, more than the
# 64 locks per thread TSan's deadlock detector can track (the local cluster's fork aborted
# in the parent), and TSan cannot see its own caches and memory reuse. Release builds keep it.
cmake -S "$CHARGEWIRE_DEPS_DIR/hardcharger-engine/duckdb" -B "$BUILD" \
  -DDUCKDB_EXTENSION_CONFIGS="$HERE/scripts/duckdb-extensions-tsan.cmake" -DENABLE_JEMALLOC=OFF \
  ${ssl_flags[@]+"${ssl_flags[@]}"}
cmake --build "$BUILD"
# dsdgen.cpp dispatches TPC-DS worker tasks. Check the compiled object itself for instrumentation.
tpcds_archive=$(find "$BUILD" -name libtpcds_extension.a -type f -print -quit)
if [ -z "$tpcds_archive" ] || ! nm -A -u "$tpcds_archive" | grep 'dsdgen.cpp.o:.* U __tsan_func_entry$' >/dev/null; then
  echo "build-tsan-duckdb.sh: the TPC-DS task generator lacks TSan instrumentation" >&2
  exit 1
fi
cmake --install "$BUILD"
if nm -D --defined-only "$CHARGEWIRE_DEPS_DIR/duckdb-install/lib/libduckdb.so" | grep -q duckdb_je_; then
  echo "build-tsan-duckdb.sh: the TSan libduckdb still has jemalloc" >&2
  exit 1
fi
if [ -n "${OPENSSL_ROOT_DIR:-}" ] \
   && readelf -d "$CHARGEWIRE_DEPS_DIR/duckdb-install/lib/libduckdb.so" | grep -E 'NEEDED.*lib(ssl|crypto)'; then
  echo "build-tsan-duckdb.sh: the TSan libduckdb loads the system OpenSSL" >&2
  exit 1
fi
cp "$BUILD/src/duckdb_static_extension_loader.c" \
  "$CHARGEWIRE_DEPS_DIR/duckdb-install/share/duckdb-static/"
