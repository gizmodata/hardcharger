# Downloads that retry: every archive the server's build fetches goes through here, so a
# transient failure of the host (GitHub's release assets answer "HTTP/1.1 618 jwt:expired"
# or time out for a few seconds) costs a short wait, not the job. CMake's own download
# (FetchContent, ExternalProject) retries only connection-level errors (curl 6, 7, 8, 15, 28,
# 35); an HTTP error status fails it at once.
#
#   hardcharger_download(URL <https url> FILE <path> [SHA256 <hex>])
#     Downloads <url> to <path>, up to HARDCHARGER_DOWNLOAD_ATTEMPTS times (5), waiting
#     HARDCHARGER_DOWNLOAD_FIRST_WAIT seconds (2) after the first failure and twice as long
#     after each next one (2, 4, 8, 16 s); no attempt starts once a wait would end
#     HARDCHARGER_DOWNLOAD_MAX_SECONDS (300) after the first began (the window curl's
#     --retry-max-time sets). An attempt ends when the transfer stalls for 60 s, never for
#     being slow. Each attempt is logged with the URL, the attempt number and the error;
#     after the last one the configure fails with the last error. A hash mismatch is not a
#     transient error: it fails at once, without retrying. A file already at <path> (with
#     the right hash) is used as is. The file appears at <path> only when complete.
#
#   hardcharger_fetchcontent_declare(<name> URL <https url> [URL_HASH SHA256=<hex>]
#                                    [<other FetchContent_Declare arguments>...])
#     FetchContent_Declare that downloads through hardcharger_download first, into
#     HARDCHARGER_DOWNLOAD_DIR (<build>/_downloads), and hands FetchContent the local file,
#     with the same hash check. With FETCHCONTENT_FULLY_DISCONNECTED or
#     FETCHCONTENT_SOURCE_DIR_<NAME> set nothing is downloaded and the URL is passed on.
#
# Only https URLs are accepted, plus http://127.0.0.1 (the tests' local server). Works in
# script mode too (cmake -P), which server/tests/test_download_retry.py uses.
include_guard(GLOBAL)

if(NOT DEFINED HARDCHARGER_DOWNLOAD_ATTEMPTS)
  set(HARDCHARGER_DOWNLOAD_ATTEMPTS 5)
endif()
if(NOT DEFINED HARDCHARGER_DOWNLOAD_FIRST_WAIT)
  set(HARDCHARGER_DOWNLOAD_FIRST_WAIT 2)
endif()
if(NOT DEFINED HARDCHARGER_DOWNLOAD_MAX_SECONDS)
  set(HARDCHARGER_DOWNLOAD_MAX_SECONDS 300)
endif()
if(NOT DEFINED HARDCHARGER_DOWNLOAD_DIR)
  set(HARDCHARGER_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_downloads")
endif()

function(hardcharger_download)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "URL;FILE;SHA256" "")
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_URL OR NOT arg_FILE)
    message(FATAL_ERROR "hardcharger_download(URL <url> FILE <path> [SHA256 <hex>]): got ${ARGN}")
  endif()
  if(NOT arg_URL MATCHES "^https://" AND NOT arg_URL MATCHES "^http://127\\.0\\.0\\.1[:/]")
    message(FATAL_ERROR "hardcharger_download: ${arg_URL} is not an https URL")
  endif()
  string(TOLOWER "${arg_SHA256}" want)
  if(want AND NOT want MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "hardcharger_download: SHA256 '${arg_SHA256}' of ${arg_URL} is not hex")
  endif()

  if(EXISTS "${arg_FILE}")
    if(NOT want)
      return()
    endif()
    file(SHA256 "${arg_FILE}" have)
    if(have STREQUAL want)
      return()
    endif()
    # Not the pinned archive (an older pin's file under the same name): fetch it again.
    file(REMOVE "${arg_FILE}")
  endif()

  get_filename_component(dir "${arg_FILE}" DIRECTORY)
  file(MAKE_DIRECTORY "${dir}")
  set(part "${arg_FILE}.part")
  string(TIMESTAMP start "%s" UTC)
  set(wait ${HARDCHARGER_DOWNLOAD_FIRST_WAIT})
  set(error "")
  set(attempt 0)
  while(attempt LESS HARDCHARGER_DOWNLOAD_ATTEMPTS)
    math(EXPR attempt "${attempt} + 1")
    if(attempt GREATER 1)
      message(STATUS "Downloading ${arg_URL} (attempt ${attempt} of ${HARDCHARGER_DOWNLOAD_ATTEMPTS})")
    else()
      message(STATUS "Downloading ${arg_URL}")
    endif()
    file(REMOVE "${part}")
    file(DOWNLOAD "${arg_URL}" "${part}" STATUS status LOG log TLS_VERIFY ON INACTIVITY_TIMEOUT 60)
    list(GET status 0 code)
    list(GET status 1 message)
    if(code EQUAL 0)
      if(want)
        file(SHA256 "${part}" have)
        if(NOT have STREQUAL want)
          file(REMOVE "${part}")
          message(FATAL_ERROR "Download of ${arg_URL}: SHA256 mismatch (expected ${want}, got ${have}). "
                              "Not retried: the server sent a different file than the one pinned.")
        endif()
      endif()
      file(RENAME "${part}" "${arg_FILE}")
      return()
    endif()
    file(REMOVE "${part}")
    # The last response's status line ("HTTP/1.1 618 jwt:expired"), when there was one.
    set(error "curl error ${code} (${message})")
    string(REGEX MATCHALL "HTTP/[0-9.]+ [0-9][0-9][0-9][^\r\n]*" responses "${log}")
    if(responses)
      list(GET responses -1 response)
      string(STRIP "${response}" response)
      string(APPEND error ", response: ${response}")
    endif()
    message(NOTICE "Download of ${arg_URL} failed (attempt ${attempt} of ${HARDCHARGER_DOWNLOAD_ATTEMPTS}): ${error}")
    if(attempt LESS HARDCHARGER_DOWNLOAD_ATTEMPTS)
      string(TIMESTAMP now "%s" UTC)
      math(EXPR after "${now} - ${start} + ${wait}")
      if(after GREATER_EQUAL HARDCHARGER_DOWNLOAD_MAX_SECONDS)
        break()
      endif()
      message(NOTICE "Retrying in ${wait} s: ${arg_URL}")
      execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep ${wait})
      math(EXPR wait "${wait} * 2")
    endif()
  endwhile()
  string(TIMESTAMP now "%s" UTC)
  math(EXPR elapsed "${now} - ${start}")
  message(FATAL_ERROR "Could not download ${arg_URL}: ${attempt} attempt(s) in ${elapsed} s "
                      "(limits: ${HARDCHARGER_DOWNLOAD_ATTEMPTS} attempts, ${HARDCHARGER_DOWNLOAD_MAX_SECONDS} s). "
                      "Last error: ${error}")
endfunction()

function(hardcharger_fetchcontent_declare name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "URL;URL_HASH" "")
  if(NOT arg_URL)
    message(FATAL_ERROR "hardcharger_fetchcontent_declare(${name}): needs one URL")
  endif()
  set(hash_args "")
  set(sha256 "")
  if(arg_URL_HASH)
    if(NOT arg_URL_HASH MATCHES "^SHA256=([0-9A-Fa-f]+)$")
      message(FATAL_ERROR "hardcharger_fetchcontent_declare(${name}): URL_HASH takes SHA256=<hex>")
    endif()
    set(sha256 "${CMAKE_MATCH_1}")
    set(hash_args URL_HASH "${arg_URL_HASH}")
  endif()
  string(TOUPPER "${name}" upper)
  if(FETCHCONTENT_FULLY_DISCONNECTED OR FETCHCONTENT_SOURCE_DIR_${upper})
    FetchContent_Declare(${name} URL "${arg_URL}" ${hash_args} ${arg_UNPARSED_ARGUMENTS})
    return()
  endif()
  # The URL's last part keeps the archive's extension; the name keeps different
  # projects' "v1.0.tar.gz" apart.
  string(REGEX REPLACE "[?#].*$" "" path "${arg_URL}")
  get_filename_component(leaf "${path}" NAME)
  set(local "${HARDCHARGER_DOWNLOAD_DIR}/${name}-${leaf}")
  if(sha256)
    hardcharger_download(URL "${arg_URL}" FILE "${local}" SHA256 "${sha256}")
  else()
    hardcharger_download(URL "${arg_URL}" FILE "${local}")
  endif()
  FetchContent_Declare(${name} URL "${local}" ${hash_args} ${arg_UNPARSED_ARGUMENTS})
endfunction()

# The URL and SHA-256 a submodule's CMakeLists.txt pins for an archive, so this build can
# fetch it first (FetchContent: the first declaration of a name wins) without copying the
# pin: `set(<url_variable> <url>)`, and the first `URL_HASH SHA256=<hex>` after the URL is
# used. Fails when the file no longer reads that way, so a change there is noticed.
function(hardcharger_submodule_pin cmakelists url_variable out_url out_sha256)
  file(READ "${cmakelists}" text)
  if(NOT text MATCHES "set\\(${url_variable} (https://[^ )\r\n]+)\\)")
    message(FATAL_ERROR "${cmakelists}: no set(${url_variable} https://...) (server/cmake/RetryDownload.cmake reads it)")
  endif()
  set(url "${CMAKE_MATCH_1}")
  string(FIND "${text}" "URL \${${url_variable}}" at)
  if(at LESS 0)
    message(FATAL_ERROR "${cmakelists}: no 'URL \${${url_variable}}' (server/cmake/RetryDownload.cmake reads it)")
  endif()
  string(SUBSTRING "${text}" ${at} -1 rest)
  if(NOT rest MATCHES "URL_HASH SHA256=([0-9a-fA-F]+)")
    message(FATAL_ERROR "${cmakelists}: no URL_HASH SHA256= after \${${url_variable}}")
  endif()
  set(${out_url} "${url}" PARENT_SCOPE)
  set(${out_sha256} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()
