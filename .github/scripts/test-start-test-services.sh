#!/usr/bin/env bash
# Validate the Compose model without starting containers, then stand in for Docker's
# assigned ports. The Linux test jobs exercise the real startup and all three services.
set -euo pipefail
compose=(docker compose -f server/tests/docker-compose.yml)
"${compose[@]}" config --format json | jq -e '
  .services.postgres.ports[0].published == "55440" and
  .services.s3.ports[0].published == "59000" and (.services | has("rbac") | not)
' >/dev/null
"${compose[@]}" -f server/tests/docker-compose.ci.yml config --format json | jq -e '
  def dynamic($target):
    (.ports | length) == 1 and .ports[0].host_ip == "127.0.0.1" and
    .ports[0].target == $target and .ports[0].published == null;
  (.services.postgres | dynamic(5432)) and (.services.s3 | dynamic(9000)) and
  (.services.rbac | dynamic(5432))
' >/dev/null

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export GITHUB_ENV="$work/env"
cat >"$work/docker" <<'DOCKER'
#!/usr/bin/env bash
set -eu
case "$*" in
  *" up -d --wait "*) touch "$GITHUB_ENV.ready"; exit 0 ;;
esac
test -e "$GITHUB_ENV.ready"
case "$*" in
  *" port postgres 5432") echo 127.0.0.1:34001 ;;
  *" port s3 9000") echo 127.0.0.1:34002 ;;
  *" port rbac 5432") echo "${TEST_BINDING:-127.0.0.1:34003}" ;;
  *) exit 1 ;;
esac
DOCKER
chmod +x "$work/docker"
export PATH="$work:$PATH"
bash .github/scripts/start-test-services.sh
diff -u - "$GITHUB_ENV" <<'EXPECTED'
HARDCHARGER_TEST_PG_PORT=34001
HARDCHARGER_TEST_S3_PORT=34002
HARDCHARGER_TEST_RBAC_PORT=34003
EXPECTED

# Reject an unexpected binding before exporting even a partial environment.
for binding in '0.0.0.0:34003' '127.0.0.1:0' '127.0.0.1:65536' $'127.0.0.1:34003\nOTHER=1'; do
  : >"$GITHUB_ENV"
  if TEST_BINDING="$binding" bash .github/scripts/start-test-services.sh 2>/dev/null; then
    echo "Unexpected binding accepted" >&2
    exit 1
  fi
  test ! -s "$GITHUB_ENV"
done
