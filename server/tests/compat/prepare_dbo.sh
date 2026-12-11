#!/usr/bin/env bash
# prepare_dbo.sh <out dir> [dbolympics commit]: what single_node_gate.py's dbo step reads, from the
# DB Olympics repository at the commit of Hardcharger's entry (default: PR #19's head, the 2.14.0
# entry with upstream main merged): <out>/rendered (the schema, session settings and 409 queries as
# systems/hardcharger gets them, from dbolympics' own `dbo-bench render`) and <out>/data/sf1 (its
# generator, seed 42). CI caches <out> by the commit. Needs git, a Rust toolchain and ~2 GB of disk.
set -euo pipefail
out=$1
commit=${2:-fdfb0b6a05f4fecc6efae2673bb122926499a63a}
repo_url=${DBO_REPO_URL:-https://github.com/prmoore77/dbolympics.git}
mkdir -p "$out"
src="$out/src"
if [ ! -d "$src/.git" ]; then git init -q "$src"; git -C "$src" remote add origin "$repo_url"; fi
git -C "$src" fetch -q --depth 1 origin "$commit"
git -C "$src" checkout -q --detach FETCH_HEAD
[ "$(git -C "$src" rev-parse HEAD)" = "$commit" ] || { echo "prepare_dbo: fetched $(git -C "$src" rev-parse HEAD), wanted $commit"; exit 1; }
(cd "$src" && cargo build --release --locked --workspace)
bin="${CARGO_TARGET_DIR:-$src/target}/release"
rm -rf "$out/rendered"
(cd "$src" && "$bin/dbo-bench" render --system hardcharger --out "$out/rendered")
n=$(find "$out/rendered" -name 'q*.sql' | wc -l | tr -d ' ')
[ "$n" -eq 409 ] || { echo "prepare_dbo: rendered $n queries, expected 409"; exit 1; }
if [ ! -f "$out/data/sf1/.complete" ]; then
  rm -rf "$out/data/sf1"
  "$bin/dbolympics" generate --sf 1 --seed 42 --out "$out/data/sf1"
  touch "$out/data/sf1/.complete"
fi
echo "$commit" > "$out/COMMIT"
echo "prepare_dbo: $out ready (dbolympics $commit, 409 queries, sf1)"
