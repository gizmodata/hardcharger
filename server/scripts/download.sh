# Downloads that retry, for the build scripts (sourced: `source "$HERE/scripts/download.sh"`).
# The shell twin of server/cmake/RetryDownload.cmake: a transient failure of the host (GitHub's
# release assets answer "HTTP/1.1 618 jwt:expired" or time out for a few seconds) costs a
# short wait, not the build. A loop here rather than curl's own --retry-all-errors: these run
# in the manylinux_2_28 container too, whose curl (7.61) doesn't have that option.
#
#   hardcharger_download <https url> <file> [<sha256>]
#     Downloads to <file> (complete or not at all), up to HARDCHARGER_DOWNLOAD_ATTEMPTS (5)
#     times, waiting HARDCHARGER_DOWNLOAD_FIRST_WAIT (2) seconds after the first failure and
#     twice as long after each next (2, 4, 8, 16 s); no attempt starts once a wait would end
#     HARDCHARGER_DOWNLOAD_MAX_SECONDS (300) after the first began. An attempt ends when the
#     transfer stalls (under 1 byte/s for 60 s), never for being slow. A wrong SHA-256 fails
#     at once, without retrying.
#   hardcharger_retry <command> [<argument>...]
#     Runs a command (a git clone or fetch) with the same attempts, waits and limit.
#
# Each failed attempt is logged with what was tried, the attempt number and the error. Only
# https URLs are accepted, plus http://127.0.0.1 (the tests' local server).

_hardcharger_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1
}

# _hardcharger_attempts <what> <command>...: the retry loop both functions share.
_hardcharger_attempts() {
  local what="$1" attempts="${HARDCHARGER_DOWNLOAD_ATTEMPTS:-5}" wait="${HARDCHARGER_DOWNLOAD_FIRST_WAIT:-2}"
  local limit="${HARDCHARGER_DOWNLOAD_MAX_SECONDS:-300}" start="$SECONDS" attempt=0 rc=0
  shift
  while [ "$attempt" -lt "$attempts" ]; do
    attempt=$((attempt + 1))
    rc=0
    "$@" || rc=$?
    [ "$rc" -ne 0 ] || return 0
    echo "$what failed (attempt $attempt of $attempts): exit status $rc" >&2
    [ "$attempt" -lt "$attempts" ] || break
    if [ $((SECONDS - start + wait)) -ge "$limit" ]; then
      echo "$what: no time for another attempt within $limit s" >&2
      break
    fi
    echo "Retrying in $wait s: $what" >&2
    sleep "$wait"
    wait=$((wait * 2))
  done
  echo "$what: giving up after $attempt attempt(s) in $((SECONDS - start)) s (last exit status $rc)" >&2
  return "$rc"
}

_hardcharger_curl() {  # url file proto: one attempt, into file.part, renamed when complete
  rm -f "$2.part"
  if curl --fail --silent --show-error --location --proto "$3" --proto-redir "$3" \
       --connect-timeout 30 --speed-limit 1 --speed-time 60 -o "$2.part" "$1"; then
    mv -f "$2.part" "$2"
  else
    local rc=$?
    rm -f "$2.part"
    return "$rc"
  fi
}

hardcharger_download() {
  local url="${1:?hardcharger_download <url> <file> [<sha256>]}" file="${2:?hardcharger_download <url> <file> [<sha256>]}"
  local want proto have
  want=$(printf '%s' "${3:-}" | tr 'A-F' 'a-f')
  case "$url" in
    https://*) proto='=https' ;;
    http://127.0.0.1:*|http://127.0.0.1/*) proto='=http' ;;
    *) echo "hardcharger_download: $url is not an https URL" >&2; return 2 ;;
  esac
  # A complete earlier download of the pinned file is used as is.
  if [ -n "$want" ] && [ -f "$file" ] && [ "$(_hardcharger_sha256 "$file")" = "$want" ]; then
    return 0
  fi
  _hardcharger_attempts "Download of $url" _hardcharger_curl "$url" "$file" "$proto" || return
  if [ -n "$want" ]; then
    have=$(_hardcharger_sha256 "$file")
    if [ "$have" != "$want" ]; then
      rm -f "$file"
      echo "Download of $url: SHA256 mismatch (expected $want, got $have); not retried" >&2
      return 1
    fi
  fi
}

hardcharger_retry() {
  _hardcharger_attempts "'$*'" "$@"
}
