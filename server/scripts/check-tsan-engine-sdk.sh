#!/usr/bin/env bash
# Inspect the published SDK on its native Linux ARM64 runner, including restored caches.
set -euo pipefail
sdk=${1:?usage: check-tsan-engine-sdk.sh SDK_PREFIX}
here=$(cd "$(dirname "$0")" && pwd)
source "$here/duckdb-source.sh"

fail() { echo "TSan engine SDK: $*" >&2; exit 1; }
[[ $(cat "$sdk/share/hardcharger-engine/commit") == "$DUCKDB_COMMIT" ]] || fail "unexpected engine commit"
[[ $(cat "$sdk/share/hardcharger-engine/platform") == linux-arm64-tsan ]] || fail "unexpected platform"
lib="$sdk/lib/libduckdb.so"
for file in include/openssl/ssl.h include/openssl/opensslv.h lib/libssl.a lib/libcrypto.a lib/libduckdb.so lib/libtpcds_extension.a; do
  [[ -s "$sdk/$file" ]] || fail "missing $file"
done

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
readelf -h "$lib" > "$work/elf"
grep -Eq 'Machine:.*AArch64' "$work/elf" || fail "libduckdb is not AArch64"
readelf -d "$lib" > "$work/needed"
ldd "$lib" >> "$work/needed"
if grep -E 'lib(ssl|crypto|jemalloc)\.so|not found' "$work/needed"; then
  fail "unexpected libduckdb runtime dependency"
fi
nm --defined-only "$lib" > "$work/symbols"
nm -D --defined-only "$lib" >> "$work/symbols"
if grep -m1 duckdb_je_ "$work/symbols"; then fail "libduckdb contains jemalloc"; fi
grep -Eq '[[:space:]]duckdb_extension_tpcds_describe$' "$work/symbols" || fail "TPC-DS is not linked in libduckdb"
nm -A -u "$sdk/lib/libtpcds_extension.a" > "$work/tpcds"
grep -Eq ':dsdgen\.cpp\.o:.* U __tsan_func_entry$' "$work/tpcds" || fail "dsdgen.cpp is not instrumented"

# Inspect the object containing each TLS routine, so instrumentation elsewhere
# in the same archive cannot satisfy the check.
check_function() {
  local elf=$1 symbol=$2
  objdump -dr --disassemble="$symbol" "$elf" > "$work/calls"
  grep -q '__tsan_' "$work/calls" || fail "$symbol lacks TSan instrumentation in $elf"
}
check_archive() {
  local archive=$1 symbol=$2 member
  nm -A -g --defined-only "$archive" > "$work/archive"
  member=$(awk -v sym="$symbol" '$NF == sym && $(NF-1) == "T" {n=split($1,a,":"); print a[n-1]}' "$work/archive")
  [[ -n "$member" ]] || fail "missing $symbol in $archive"
  ar p "$archive" "$member" > "$work/openssl.o"
  check_function "$work/openssl.o" "$symbol"
}
check_function "$lib" ASN1_STRING_cmp
check_archive "$sdk/lib/libcrypto.a" ASN1_STRING_cmp
check_archive "$sdk/lib/libssl.a" SSL_new
echo "Verified linux-arm64-tsan SDK for $DUCKDB_COMMIT"
