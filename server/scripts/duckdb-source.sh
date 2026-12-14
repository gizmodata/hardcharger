# Source and extension ABI used by all Hardcharger builds.
DUCKDB_REPOSITORY=https://github.com/gizmodata/hardcharger-engine.git
DUCKDB_COMMIT=a64fe4d2df2516dc7c7b5a7925e22f359badc8a0
DUCKDB_VERSION_NAME=v2.0.1
HARDCHARGER_ENGINE_TAG=v2.0.4
# Digest of the engine release's SHA256SUMS. Update with the tag and source commit.
HARDCHARGER_ENGINE_MANIFEST_SHA256=9cac05e24adaba722ffbf9c7c82a00ffb7a1a8330bf7d9b6ee5a82ef13f37277

prepare_duckdb_source() {
  if [ ! -e "$SRC/.git" ]; then
    git init --quiet "$SRC"
    git -C "$SRC" remote add origin "$DUCKDB_REPOSITORY"
  fi
  if ! git -C "$SRC" cat-file -e "$DUCKDB_COMMIT^{commit}" 2>/dev/null; then
    source "$HERE/scripts/download.sh"
    hardcharger_retry git -C "$SRC" fetch --quiet --depth 1 --no-tags "$DUCKDB_REPOSITORY" "$DUCKDB_COMMIT"
  fi
  git -C "$SRC" checkout --quiet --detach "$DUCKDB_COMMIT"
  cmake -DDUCKDB_SOURCE_DIR="$SRC" -P "$HERE/scripts/retire-ducklake-patch.cmake"
}

build_native_duckdb() {
  local extensions="$1" profile="$2" prefix="$CHARGEWIRE_DEPS_DIR/duckdb-install"
  local build="$CHARGEWIRE_DEPS_DIR/hardcharger-engine/duckdb-build"
  cmake -S "$SRC" -B "$build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DOVERRIDE_GIT_DESCRIBE="$DUCKDB_VERSION_NAME" -DDUCKDB_OPTIMIZATION_PROFILE="$profile" \
    '-DDUCKDB_CAPABILITIES=httplib;loadable_extensions' -DDUCKDB_EXTENSION_CONFIGS="$extensions" \
    -DBUILD_EXTENSIONS="" -DBUILD_SHELL=OFF -DBUILD_UNITTESTS=OFF -DENABLE_SANITIZER=OFF -DENABLE_UBSAN=OFF
  cmake --build "$build"
  cmake --install "$build"
  cp "$SRC/src/include/duckdb_v2.h" "$SRC/src/include/duckdb.hpp" "$prefix/include/"
  cp -R "$SRC/src/include/duckdb/." "$prefix/include/duckdb/"
}
