#!/usr/bin/env bash
# Keep local Compose defaults. Linux CI discovers each binding after Docker reserves it.
set -euo pipefail
: "${GITHUB_ENV:?the runner environment file is required}"
compose=(docker compose -p "${COMPOSE_PROJECT_NAME:-hardcharger-tests-ci}"
         -f server/tests/docker-compose.yml -f server/tests/docker-compose.ci.yml)
"${compose[@]}" up -d --wait postgres s3 rbac

port() {
  local binding
  binding=$("${compose[@]}" port "$1" "$2")
  if [[ ! $binding =~ ^127\.0\.0\.1:([1-9][0-9]{0,4})$ ]] || (( BASH_REMATCH[1] > 65535 )); then
    echo "Expected one loopback port for $1" >&2
    return 1
  fi
  echo "${BASH_REMATCH[1]}"
}

pg=$(port postgres 5432)
s3=$(port s3 9000)
rbac=$(port rbac 5432)
{
  echo "HARDCHARGER_TEST_PG_PORT=$pg"
  echo "HARDCHARGER_TEST_S3_PORT=$s3"
  echo "HARDCHARGER_TEST_RBAC_PORT=$rbac"
} >> "$GITHUB_ENV"
