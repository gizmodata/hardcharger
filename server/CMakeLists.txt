cmake_minimum_required(VERSION 3.28)
project(hardcharger VERSION 2.15.2 LANGUAGES C CXX)
# The pre-release part of the version, after PROJECT_VERSION (which takes numbers only): ""
# for a release (tag vX.Y.Z), "-rc.N" for a release candidate (tag vX.Y.Z-rc.N). Every
# reported version is HARDCHARGER_VERSION, the two together. .github/scripts/release.sh
# (the release jobs, the MSI) and ui/scripts/version.mjs read this line as written.
set(HARDCHARGER_VERSION_SUFFIX "")
if(HARDCHARGER_VERSION_SUFFIX STREQUAL "")
  set(HARDCHARGER_VERSION_TWEAK 0)
elseif(HARDCHARGER_VERSION_SUFFIX MATCHES "^-rc\\.([1-9][0-9]*)$" AND CMAKE_MATCH_1 LESS_EQUAL 65535)
  # Windows' numeric FILEVERSION/PRODUCTVERSION carry N in their fourth field.
  set(HARDCHARGER_VERSION_TWEAK "${CMAKE_MATCH_1}")
else()
  message(FATAL_ERROR "HARDCHARGER_VERSION_SUFFIX is \"${HARDCHARGER_VERSION_SUFFIX}\": use \"\" or \"-rc.N\" (N 1-65535)")
endif()
set(HARDCHARGER_VERSION "${PROJECT_VERSION}${HARDCHARGER_VERSION_SUFFIX}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# std::stop_token (C++20; the cluster's cancellation): libc++ before LLVM 20 (Xcode 16's, the
# Android NDK r28's) still files it under its experimental features, so it is declared only with
# _LIBCPP_ENABLE_EXPERIMENTAL. It is header-only (no libc++experimental to link), so the macro
# alone is enough; it is set only where the header needs it.
include(CheckCXXSourceCompiles)
# Compile only (no link): the probe asks what the headers declare, and links fail for other
# reasons in cross builds (iOS, Android).
set(_hc_try_compile_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(_hc_stop_token_probe "#include <stop_token>\nint main() { std::stop_source s; std::stop_token t = s.get_token(); return t.stop_requested() ? 1 : 0; }")
check_cxx_source_compiles("${_hc_stop_token_probe}" HARDCHARGER_HAS_STOP_TOKEN)
if(NOT HARDCHARGER_HAS_STOP_TOKEN)
  set(CMAKE_REQUIRED_DEFINITIONS -D_LIBCPP_ENABLE_EXPERIMENTAL)
  check_cxx_source_compiles("${_hc_stop_token_probe}" HARDCHARGER_HAS_STOP_TOKEN_EXPERIMENTAL)
  unset(CMAKE_REQUIRED_DEFINITIONS)
  if(NOT HARDCHARGER_HAS_STOP_TOKEN_EXPERIMENTAL)
    message(FATAL_ERROR "this C++ standard library has no std::stop_token (C++20), even with _LIBCPP_ENABLE_EXPERIMENTAL")
  endif()
  add_compile_definitions($<$<COMPILE_LANGUAGE:CXX>:_LIBCPP_ENABLE_EXPERIMENTAL>)
endif()
set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_hc_try_compile_type}")

include(FetchContent)
# Every archive is downloaded through hardcharger_fetchcontent_declare: retries with
# exponential backoff up to a limit, the same hash checks (cmake/RetryDownload.cmake).
include(cmake/RetryDownload.cmake)

# MSVC: the static C runtime (/MT) for everything, as DuckDB always builds with it.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Hardening of the Linux binaries (glibc; Android's NDK sets its own): for everything compiled
# here (the server, the client, Chargewire, yaml-cpp, zlib; DuckDB, Arrow and OpenSSL are built
# by scripts/ and linked as archives):
#  - stack protector (strong) and stack-clash protection;
#  - _FORTIFY_SOURCE=3 (checked string and memory calls; the manylinux_2_28 image's glibc 2.28
#    headers give level 2) in optimized builds, never in sanitizer builds (it hides their
#    interceptors' findings);
#  - _GLIBCXX_ASSERTIONS: libstdc++'s cheap precondition checks (bounds of operator[], front()
#    of an empty container, ...): a violation aborts instead of reading or writing out of bounds;
#  - a position-independent executable (ASLR for the program itself; the dependency archives
#    are built position-independent), full RELRO (-z relro -z now: the GOT is read-only after
#    start-up) and a non-executable stack.
# server/scripts/check-hardening.sh checks the result (CI runs it on the release binaries).
option(HARDCHARGER_HARDENING "Hardening compile and link flags (Linux)" ON)
if(HARDCHARGER_HARDENING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID AND NOT MSVC)
  add_compile_options(-fstack-protector-strong -fstack-clash-protection
                      $<$<COMPILE_LANGUAGE:CXX>:-D_GLIBCXX_ASSERTIONS>)
  if(NOT "${CMAKE_C_FLAGS} ${CMAKE_CXX_FLAGS}" MATCHES "-fsanitize")
    add_compile_options("$<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=3>")
  endif()
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  include(CheckPIESupported)
  check_pie_supported(LANGUAGES C CXX)
  add_link_options(-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
endif()

# Warnings, as each compiler spells them: in Hardcharger's own targets only (the dependencies'
# headers are SYSTEM includes, so their warnings stay theirs). HARDCHARGER_WERROR (CI's builds
# turn it on) makes them errors; a local build keeps them warnings.
option(HARDCHARGER_WERROR "Treat warnings in Hardcharger's own code as errors (CI)" OFF)
if(MSVC)
  set(HARDCHARGER_WARNINGS /W3)
  set(HARDCHARGER_AUTHZ_WARNINGS /W3)
  # getenv, fopen and friends are standard C++; MSVC's _s replacements are not portable.
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  set(HARDCHARGER_WARNINGS -Wall -Wextra)
  set(HARDCHARGER_AUTHZ_WARNINGS -Wall -Wextra -Wno-unused-parameter)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Clang's thread-safety analysis: the mutexes and what they guard (src/thread_annotations.hpp).
    list(APPEND HARDCHARGER_WARNINGS -Wthread-safety)
    list(APPEND HARDCHARGER_AUTHZ_WARNINGS -Wthread-safety)
  endif()
endif()
if(HARDCHARGER_WERROR)
  if(MSVC)
    list(APPEND HARDCHARGER_WARNINGS /WX)
    list(APPEND HARDCHARGER_AUTHZ_WARNINGS /WX)
  else()
    list(APPEND HARDCHARGER_WARNINGS -Werror)
    list(APPEND HARDCHARGER_AUTHZ_WARNINGS -Werror)
  endif()
endif()

# DuckDB 2.0 and Arrow C++ (IPC only), built by scripts/build-deps.sh.
set(HARDCHARGER_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/.deps" CACHE PATH "Pinned dependency builds")
set(CHARGEWIRE_ARROW_PREFIX "${HARDCHARGER_DEPS}/arrow-install" CACHE PATH "" FORCE)
set(CHARGEWIRE_DUCKDB_PREFIX "${HARDCHARGER_DEPS}/duckdb-install" CACHE PATH "" FORCE)

# The CPU target the dependencies were built for (scripts/cpu-target.sh: optimized or
# baseline), as their installs record it; an install from before the record is optimized.
# On Linux x86_64 the optimized build's DuckDB needs x86-64-v3 (AVX2) and its Arrow
# x86-64-v2 (SSE4.2), so each program checks the CPU before anything else runs
# (src/cpu_check.c, issue #62); the baseline build runs on any x86-64 CPU and checks nothing.
set(HARDCHARGER_CPU_TARGET "")
foreach(_dep_prefix "${CHARGEWIRE_DUCKDB_PREFIX}" "${CHARGEWIRE_ARROW_PREFIX}")
  set(_dep_target optimized)
  if(EXISTS "${_dep_prefix}/share/hardcharger-cpu-target")
    file(STRINGS "${_dep_prefix}/share/hardcharger-cpu-target" _dep_target LIMIT_COUNT 1)
  endif()
  if(NOT _dep_target MATCHES "^(optimized|baseline)$")
    message(FATAL_ERROR "${_dep_prefix}/share/hardcharger-cpu-target says '${_dep_target}'")
  endif()
  if(HARDCHARGER_CPU_TARGET STREQUAL "")
    set(HARDCHARGER_CPU_TARGET "${_dep_target}")
  elseif(NOT HARDCHARGER_CPU_TARGET STREQUAL _dep_target)
    message(FATAL_ERROR "DuckDB and Arrow in ${HARDCHARGER_DEPS} were built for different CPU targets "
                        "(${HARDCHARGER_CPU_TARGET}, ${_dep_target}): rebuild one with HARDCHARGER_CPU_TARGET")
  endif()
endforeach()
set(HARDCHARGER_CPU_SERVER_LEVEL 0)
set(HARDCHARGER_CPU_CLIENT_LEVEL 0)
# The baseline Linux x86_64 build also builds in the extensions people load most (httpfs,
# ducklake, postgres_scanner, sqlite_scanner: DuckDB's downloadable ones need x86-64-v3, so on an older CPU
# the server refuses to load any, src/authz/extension_cpu_guard.cc), with the libraries they
# link (scripts/build-extension-deps.sh), as the mobile builds do.
set(HARDCHARGER_BASELINE_LINUX OFF)
set(HARDCHARGER_NATIVE_EXTENSIONS core_functions parquet json icu)
if(HARDCHARGER_CPU_TARGET STREQUAL "baseline" AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  set(HARDCHARGER_BASELINE_LINUX ON)
  list(APPEND HARDCHARGER_NATIVE_EXTENSIONS httpfs ducklake postgres_scanner sqlite_scanner)
  string(JOIN ", " _built_in ${HARDCHARGER_NATIVE_EXTENSIONS})
  add_compile_definitions(HARDCHARGER_BASELINE_BUILD "HARDCHARGER_BUILT_IN_EXTENSIONS=\"${_built_in}\"")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$"
   AND CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang)$" AND HARDCHARGER_CPU_TARGET STREQUAL "optimized")
  set(HARDCHARGER_CPU_SERVER_LEVEL 3)  # DuckDB's CLI profile
  set(HARDCHARGER_CPU_CLIENT_LEVEL 2)  # Arrow's default SIMD level; the client has no DuckDB
endif()
message(STATUS "Hardcharger CPU target: ${HARDCHARGER_CPU_TARGET} (server checks x86-64-v${HARDCHARGER_CPU_SERVER_LEVEL}, "
               "client x86-64-v${HARDCHARGER_CPU_CLIENT_LEVEL}; v0 = no check)")
function(hardcharger_cpu_check target level)
  if(level GREATER 0)
    target_sources(${target} PRIVATE src/cpu_check.c)
    target_compile_definitions(${target} PRIVATE HARDCHARGER_CPU_REQUIRE=${level}
      "HARDCHARGER_CPU_BASELINE_NAME=\"hardcharger-linux-amd64-baseline.tar.gz at https://github.com/gizmodata/hardcharger/releases\"")
  endif()
endfunction()

# HARDCHARGER_STATIC (the release builds): DuckDB, with its built-in extensions, links in
# statically, as Arrow, Boost, yaml-cpp, replxx and (with OPENSSL_USE_STATIC_LIBS) OpenSSL
# always do. The binaries then need only the C/C++ runtime and, on macOS, OS frameworks.
# Otherwise they link libduckdb's shared library (the sanitizer and developer builds).
option(HARDCHARGER_STATIC "Link DuckDB statically (release builds)" OFF)
# HARDCHARGER_EMBEDDED: the server as a library an app runs in its own process
# (hardcharger_embedded, embedded/hardcharger_embedded.h), as the iOS app does (ios/,
# ios/scripts/build-server-ios.sh, which cross-compiles with ios/cmake/ios.toolchain.cmake).
# It builds that library and its smoke test instead of the programs and their tests.
option(HARDCHARGER_EMBEDDED "Build the server as a library for an app (the iOS app)" OFF)
option(HARDCHARGER_ANDROID_PLAY "Android distribution with bundled extensions only" OFF)
if(HARDCHARGER_ANDROID_PLAY AND NOT (ANDROID AND HARDCHARGER_STATIC AND HARDCHARGER_EMBEDDED))
  message(FATAL_ERROR "HARDCHARGER_ANDROID_PLAY requires an embedded, statically linked Android build")
endif()
if(HARDCHARGER_STATIC)
  # DuckDB's archives: the extensions first, then its vendored libraries and the engine,
  # with the libraries the extensions link (scripts/build-extension-deps.sh; deps-duckdb.sh
  # keeps copies in the install's lib/static-deps). The engine
  # and the extensions refer to each other, so GNU ld scans the group until it settles.
  # DuckDB's generated loader registers every built-in extension before main() (in a
  # shared libduckdb, the library does that itself); as an interface source, it is
  # compiled into every program that links DuckDB.
  set(_duckdb_lib "${CHARGEWIRE_DUCKDB_PREFIX}/lib")
  if(IOS OR ANDROID)
    file(GLOB _duckdb_extensions "${_duckdb_lib}/lib*_extension.a")
  else()
    # Explicitly limit native builds, even if an old install prefix contains extra archives.
    set(_duckdb_extensions)
    foreach(_extension IN LISTS HARDCHARGER_NATIVE_EXTENSIONS)
      list(APPEND _duckdb_extensions "${_duckdb_lib}/lib${_extension}_extension.a")
    endforeach()
  endif()
  file(GLOB _duckdb_vendored "${_duckdb_lib}/libduckdb_*.a")
  list(REMOVE_ITEM _duckdb_vendored "${_duckdb_lib}/libduckdb_static.a")
  set(_duckdb_loader "${CHARGEWIRE_DUCKDB_PREFIX}/share/duckdb-static/duckdb_static_extension_loader.c")
  if(HARDCHARGER_ANDROID_PLAY)
    # DuckDB 2.0 keeps executable extension installation/loading in separate archives.
    # Exclude that code entirely, not just a setting an administrator could turn on.
    list(REMOVE_ITEM _duckdb_vendored "${_duckdb_lib}/libduckdb_loadable_extensions.a"
         "${_duckdb_lib}/libduckdb_httplib.a")
    set(_duckdb_extensions)
    foreach(_extension autocomplete tpch httpfs ducklake postgres_scanner core_functions parquet json icu)
      list(APPEND _duckdb_extensions "${_duckdb_lib}/lib${_extension}_extension.a")
    endforeach()
    set(_duckdb_loader "${CMAKE_CURRENT_SOURCE_DIR}/../android/native/bundled_extensions.c")
  endif()
  set(_duckdb_archives ${_duckdb_extensions} ${_duckdb_vendored} "${_duckdb_lib}/libduckdb_static.a")
  if(IOS OR ANDROID OR HARDCHARGER_BASELINE_LINUX)
    list(APPEND _duckdb_archives "${_duckdb_lib}/static-deps/libpq.a"
         "${_duckdb_lib}/static-deps/libroaring.a" "${_duckdb_lib}/static-deps/libcurl.a")
  endif()
  foreach(_archive IN LISTS _duckdb_archives)
    if(NOT EXISTS "${_archive}")
      message(FATAL_ERROR "HARDCHARGER_STATIC: ${_archive} is missing (scripts/build-deps.sh duckdb)")
    endif()
  endforeach()
  find_package(OpenSSL 3 REQUIRED)
  find_package(Threads REQUIRED)
  add_library(hardcharger_duckdb INTERFACE)
  target_sources(hardcharger_duckdb INTERFACE
                 "${_duckdb_loader}"
                 "${CHARGEWIRE_DUCKDB_PREFIX}/share/duckdb-static/static_extension_autoregister.cpp")
  target_include_directories(hardcharger_duckdb SYSTEM INTERFACE "${CHARGEWIRE_DUCKDB_PREFIX}/include")
  if(IOS)
    # As macOS, with the build's libcurl (in the archives); libcurl also uses the
    # system's proxy settings (SystemConfiguration).
    target_link_libraries(hardcharger_duckdb INTERFACE ${_duckdb_archives} OpenSSL::SSL OpenSSL::Crypto
                          "-framework CoreFoundation" "-framework Security" "-framework SystemConfiguration"
                          Threads::Threads)
  elseif(APPLE)
    # ld64 resolves archives in any order. TLS and system certificate support use OS frameworks.
    target_link_libraries(hardcharger_duckdb INTERFACE ${_duckdb_archives} OpenSSL::SSL OpenSSL::Crypto
                          "-framework CoreFoundation" "-framework Security" Threads::Threads)
  else()
    # Keep OpenSSL inside the archive group for static DuckDB TLS/extension downloads.
    target_link_libraries(hardcharger_duckdb INTERFACE
                          "$<LINK_GROUP:RESCAN,${_duckdb_archives},${OPENSSL_SSL_LIBRARY},${OPENSSL_CRYPTO_LIBRARY}>"
                          OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})
  endif()
  # chargewire links DuckDB through DUCKDB_LIBRARY; find_library leaves a set value alone.
  set(DUCKDB_LIBRARY hardcharger_duckdb CACHE STRING "DuckDB, statically" FORCE)
endif()

# The Chargewire server SDK and its DuckDB backend, and its client library (for the
# command-line client). Its own tests (chargewire-client-tests) build on request only.
set(CHARGEWIRE_BUILD_TESTS ON)
# Chargewire's archives (Boost; googletest, which this build's unit tests use too), declared
# here first so they download through the retrying helper: FetchContent keeps the first
# declaration of a name, and Chargewire's own then reuses it. Their pins stay in Chargewire.
set(_chargewire_cmakelists "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/chargewire/cpp/CMakeLists.txt")
hardcharger_submodule_pin("${_chargewire_cmakelists}" CHARGEWIRE_BOOST_URL _boost_url _boost_sha256)
hardcharger_fetchcontent_declare(
  Boost
  URL ${_boost_url}
  URL_HASH SHA256=${_boost_sha256}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  EXCLUDE_FROM_ALL)
hardcharger_submodule_pin("${_chargewire_cmakelists}" CHARGEWIRE_GTEST_URL _gtest_url _gtest_sha256)
hardcharger_fetchcontent_declare(
  googletest
  URL ${_gtest_url}
  URL_HASH SHA256=${_gtest_sha256}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
# SYSTEM: its headers (and DuckDB's, which it passes on) are includes of a dependency here.
add_subdirectory(../third_party/chargewire/cpp chargewire EXCLUDE_FROM_ALL SYSTEM)
if(MSVC)
  # DuckDB 2.0.1's shared_ptr wrapper uses the C++20-deprecated atomic free functions.
  target_compile_definitions(chargewire_duckdb PUBLIC _SILENCE_CXX20_OLD_SHARED_PTR_ATOMIC_SUPPORT_DEPRECATION_WARNING)
endif()

# jwt-cpp 0.7.2 (header-only; Boost.JSON traits).
set(JWT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(JWT_DISABLE_PICOJSON ON CACHE BOOL "" FORCE)
hardcharger_fetchcontent_declare(
  jwt-cpp
  URL https://github.com/Thalhammer/jwt-cpp/archive/refs/tags/v0.7.2.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SYSTEM)
FetchContent_MakeAvailable(jwt-cpp)

# yaml-cpp 0.9.0, for the config file.
set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
set(YAML_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(YAML_MSVC_SHARED_RT OFF CACHE BOOL "" FORCE)  # MSVC: the static C runtime, as everything else
hardcharger_fetchcontent_declare(
  yaml-cpp
  URL https://github.com/jbeder/yaml-cpp/archive/refs/tags/yaml-cpp-0.9.0.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SYSTEM)
FetchContent_MakeAvailable(yaml-cpp)

# The Chargewire specification's version (the startup banner names it): its OpenAPI
# document's info.version.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/chargewire/spec/openapi.yaml" _chargewire_openapi LIMIT 4096)
if(NOT _chargewire_openapi MATCHES "\ninfo:\r?\n  title: Chargewire\r?\n  version: ([0-9]+\\.[0-9]+\\.[0-9]+)\r?\n")
  message(FATAL_ERROR "third_party/chargewire/spec/openapi.yaml: no info.version for Chargewire")
endif()
set(CHARGEWIRE_SPEC_VERSION "${CMAKE_MATCH_1}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/chargewire/spec/openapi.yaml")
configure_file(src/version.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp" @ONLY)

# The web UI, embedded when HARDCHARGER_WEB_UI names a build of ui/ (cmake/web_ui.cmake).
include(cmake/web_ui.cmake)

# THIRD_PARTY_NOTICES.md, embedded in both binaries for --licenses (cmake/third_party_notices.cmake).
include(cmake/third_party_notices.cmake)

# zlib 1.4 (static), which inflates the embedded UI for a client that doesn't take gzip.
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)
hardcharger_fetchcontent_declare(
  zlib
  URL https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.gz
  URL_HASH SHA256=02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  EXCLUDE_FROM_ALL
  SYSTEM)
FetchContent_MakeAvailable(zlib)

# Access control (role-based). The one part of Hardcharger that uses DuckDB's
# internal C++ headers (the plan check reads DuckDB's logical plans); the rest of the
# server includes only src/authz/authz.hpp. It must be compiled exactly as libduckdb was
# (Release, no DuckDB debug or safety switches): its symbols are mangled with DuckDB's
# template arguments, so a mismatch is undefined behaviour, not a link error.
find_package(OpenSSL 3 REQUIRED)
# An object library: its objects go into hardcharger_core, as it and the rest of the
# server call each other (logging, audit), which static libraries linked in one order
# can't express for GNU ld.
add_library(hardcharger_authz OBJECT
  src/authz/audit_fields.cc
  src/authz/authz.cc
  src/authz/ddl.cc
  src/authz/ducklake_calls.cc
  src/authz/ducklake_plan_guard.cc
  src/authz/enforcement.cc
  src/authz/engine.cc
  src/authz/extension_cpu_guard.cc
  src/authz/file_guard.cc
  src/authz/gate.cc
  src/authz/introspection.cc
  src/authz/locations.cc
  src/authz/model.cc
  src/authz/opa.cc
  src/authz/password.cc
  src/authz/macros.cc
  src/authz/name_scope.cc
  src/authz/policies.cc
  src/authz/ranger/audit_sink.cc
  src/authz/ranger/client.cc
  src/authz/ranger/evaluator.cc
  src/authz/ranger/policy_set.cc
  src/authz/read_only.cc
  src/authz/resolver.cc
  src/authz/storage_access.cc
  src/authz/store.cc
  src/authz/triggers.cc
  src/authz/types.cc
  src/authz/views.cc)
target_include_directories(hardcharger_authz PRIVATE src)
target_include_directories(hardcharger_authz SYSTEM PRIVATE
                           "${CHARGEWIRE_DUCKDB_PREFIX}/include/duckdb_third_party")
target_link_libraries(hardcharger_authz PUBLIC chargewire_duckdb OpenSSL::Crypto)
target_compile_options(hardcharger_authz PRIVATE ${HARDCHARGER_AUTHZ_WARNINGS})

# SQL as DuckDB's own tokenizer reads it (src/sql_lex.hpp), for the log masking, and the
# parse guard (src/parse_guard.hpp), DuckDB's parser hook that refuses the statement shapes
# its parser cannot be handed safely. Like the access control they use DuckDB's C++ headers
# (the tokenizer class its parser runs), so they are compiled the same way.
add_library(hardcharger_sql_lex OBJECT src/sql_lex.cc src/parse_guard.cc)
target_include_directories(hardcharger_sql_lex PRIVATE src)
target_include_directories(hardcharger_sql_lex SYSTEM PRIVATE
                           "${CHARGEWIRE_DUCKDB_PREFIX}/include/duckdb_third_party")
target_link_libraries(hardcharger_sql_lex PUBLIC chargewire_duckdb)
target_compile_options(hardcharger_sql_lex PRIVATE ${HARDCHARGER_AUTHZ_WARNINGS})

# The plan-based distributed planner (src/plan/): it reads DuckDB's optimized logical plan and
# writes stage SQL with DuckDB's plan exporter, so like the access control it uses DuckDB's
# internal C++ headers and is compiled the same way.
add_library(hardcharger_plan OBJECT
  src/plan/export.cc
  src/plan/extract.cc
  src/plan/estimates.cc
  src/plan/placement.cc
  src/plan/shares.cc)
target_include_directories(hardcharger_plan PRIVATE src)
target_include_directories(hardcharger_plan SYSTEM PRIVATE
                           "${CHARGEWIRE_DUCKDB_PREFIX}/include/duckdb_third_party")
target_link_libraries(hardcharger_plan PUBLIC chargewire_duckdb)
target_compile_options(hardcharger_plan PRIVATE ${HARDCHARGER_AUTHZ_WARNINGS})

# The web UI and its relay, engine-free: the server and the `hardcharger ui` command both
# link it (platform.cc is the operating-system helpers both need).
add_library(hardcharger_web STATIC
  src/platform.cc
  src/web_relay.cc
  src/web_ui.cc
  "${CMAKE_CURRENT_BINARY_DIR}/generated/web_ui_files.cc")
target_include_directories(hardcharger_web PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(hardcharger_web PUBLIC chargewire Boost::url OpenSSL::SSL OpenSSL::Crypto
                      PRIVATE ZLIB::ZLIBSTATIC)
target_compile_options(hardcharger_web PRIVATE ${HARDCHARGER_WARNINGS})
if(IOS)
  target_compile_definitions(hardcharger_web PRIVATE HARDCHARGER_IOS)
endif()
if(WIN32)
  target_link_libraries(hardcharger_web PUBLIC crypt32 iphlpapi advapi32 shell32)  # certificate store, local interface addresses, private-directory ACLs, the wide command line
endif()

# Fault hooks for tests that need a node to misbehave (tests marked test_hooks). Never in a
# release build: the shipped binary is built without it, and the hooks' names are not in it.
option(HARDCHARGER_TEST_HOOKS "Compile test-only fault hooks into the server (never for release)" OFF)
if(HARDCHARGER_TEST_HOOKS)
  set_source_files_properties(src/engine.cc src/cluster_placement.cc PROPERTIES COMPILE_DEFINITIONS HARDCHARGER_TEST_HOOKS=1)
endif()

# The cluster CA and node certificates (hardcharger cluster-cert, cluster init, and the
# server's --local-cluster), shared by the client and the server.
add_library(hardcharger_cluster_pki STATIC client/cluster_cert.cc)
target_link_libraries(hardcharger_cluster_pki PUBLIC OpenSSL::Crypto)
target_compile_options(hardcharger_cluster_pki PRIVATE ${HARDCHARGER_WARNINGS})

# Everything but main(), shared by the server and the unit tests.
add_library(hardcharger_core STATIC
  src/admission.cc
  src/audit.cc
  src/auth.cc
  src/catalog_log.cc
  src/cluster.cc
  src/cluster_objects.cc
  src/cluster_transaction.cc
  src/cluster_runtime_filter.cc
  src/cluster_ndv.cc
  src/cluster_placement.cc
  src/write_orphans.cc
  src/cluster_memory.cc
  src/exchange.cc
  src/exchange_operators.cc
  src/exchange_net.cc
  src/exchange_stage.cc
  src/exchange_object.cc
  src/cluster_planner.cc
  src/config.cc
  src/engine.cc
  src/guards.cc
  src/health.cc
  src/http_client.cc
  src/identity_provider.cc
  src/instance_info.cc
  src/internal_sql.cc
  src/instrumentation.cc
  src/jwks.cc
  src/local_cluster.cc
  src/logging.cc
  src/login_guard.cc
  src/metrics.cc
  src/oauth.cc
  src/patterns.cc
  src/redact.cc
  src/sessions.cc
  src/settings.cc
  src/sql_functions.cc
  src/sql_text.cc
  src/startup_banner.cc
  src/tokens.cc
  src/verify_credentials.cc)
target_include_directories(hardcharger_core PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(hardcharger_core SYSTEM PRIVATE
                           "${CHARGEWIRE_DUCKDB_PREFIX}/include/duckdb_third_party")
target_sources(hardcharger_core PRIVATE $<TARGET_OBJECTS:hardcharger_authz>)
target_sources(hardcharger_core PRIVATE $<TARGET_OBJECTS:hardcharger_sql_lex>)
target_sources(hardcharger_core PRIVATE $<TARGET_OBJECTS:hardcharger_plan>)
target_link_libraries(hardcharger_core PUBLIC hardcharger_web chargewire_duckdb chargewire_client OpenSSL::Crypto jwt-cpp::jwt-cpp
                      yaml-cpp::yaml-cpp hardcharger_cluster_pki)
target_compile_options(hardcharger_core PRIVATE ${HARDCHARGER_WARNINGS})
if(IOS)
  target_compile_definitions(hardcharger_core PRIVATE HARDCHARGER_IOS)
endif()
if(HARDCHARGER_ANDROID_PLAY)
  target_compile_definitions(hardcharger_core PRIVATE HARDCHARGER_ANDROID_PLAY)
endif()
if(WIN32)
  target_link_libraries(hardcharger_core PUBLIC crypt32 iphlpapi advapi32)  # certificate store, local interface addresses and private-directory ACLs
endif()

function(hardcharger_rpath target)
  if(HARDCHARGER_STATIC)
    return()  # nothing to find at run time
  elseif(APPLE)
    set_target_properties(${target} PROPERTIES BUILD_RPATH "${CHARGEWIRE_DUCKDB_PREFIX}/lib"
                                               INSTALL_RPATH "@executable_path/../lib")
  else()
    set_target_properties(${target} PROPERTIES BUILD_RPATH "${CHARGEWIRE_DUCKDB_PREFIX}/lib"
                                               INSTALL_RPATH "\$ORIGIN/../lib")
  endif()
endfunction()

# The command-line client's library (client/), on the Chargewire client library, with
# replxx for line editing (built by scripts/build-replxx.sh at its pinned release).
set(HARDCHARGER_REPLXX_PREFIX "${HARDCHARGER_DEPS}/replxx-install" CACHE PATH "replxx install prefix")
find_package(Threads REQUIRED)  # replxx's config names Threads::Threads
find_package(replxx CONFIG REQUIRED PATHS "${HARDCHARGER_REPLXX_PREFIX}" NO_DEFAULT_PATH)
add_library(hardcharger_client STATIC
  client/client_config.cc
  client/cluster_local.cc
  client/command_processor.cc
  client/geometry.cc
  client/oauth_flow.cc
  client/output_renderer.cc
  client/variant.cc
  client/pager.cc
  client/password_prompt.cc
  client/platform.cc
  client/plain_http_probe.cc
  client/shell_completer.cc
  client/shell_loop.cc
  client/sql_processor.cc
  client/syntax_highlighter.cc
  client/ui_command.cc
  client/chargewire_connection.cc)
target_include_directories(hardcharger_client PUBLIC client "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(hardcharger_client PUBLIC chargewire_client hardcharger_web replxx::replxx OpenSSL::Crypto hardcharger_cluster_pki)
target_compile_options(hardcharger_client PRIVATE ${HARDCHARGER_WARNINGS})
if(WIN32)
  # windows.h without GDI: its ERROR macro would replace CommandResult::ERROR.
  target_compile_definitions(hardcharger_client PUBLIC NOGDI)
endif()
if(HARDCHARGER_EMBEDDED)
  # The server for an app's process: main.cc as hardcharger_server_main, with the hooks of
  # src/embedding.hpp, behind embedded/hardcharger_embedded.h. The smoke test starts,
  # uses and stops a server through that API, twice, as an app would.
  file(STRINGS ../third_party/chargewire/cpp/CMakeLists.txt _chargewire_project REGEX "^project\\(chargewire VERSION ")
  string(REGEX REPLACE "^project\\(chargewire VERSION ([0-9.]+).*" "\\1" HARDCHARGER_CHARGEWIRE_VERSION "${_chargewire_project}")
  # With the console (embedded/console.cc): the `hardcharger` client's own statement
  # splitting, dot commands and output formatting, for an app's SQL console.
  add_library(hardcharger_embedded STATIC src/main.cc src/embedding.cc embedded/console.cc)
  target_compile_definitions(hardcharger_embedded PRIVATE HARDCHARGER_EMBEDDED main=hardcharger_server_main
                             HARDCHARGER_CHARGEWIRE_VERSION="${HARDCHARGER_CHARGEWIRE_VERSION}")
  target_include_directories(hardcharger_embedded PUBLIC embedded)
  target_link_libraries(hardcharger_embedded PUBLIC hardcharger_core hardcharger_notices hardcharger_client)
  target_compile_options(hardcharger_embedded PRIVATE ${HARDCHARGER_WARNINGS})
  if(HARDCHARGER_STATIC)
    target_compile_definitions(hardcharger_embedded PRIVATE HARDCHARGER_STATIC_DUCKDB)
  endif()
  if(ANDROID)
    add_library(hardcharger_android SHARED ../android/native/bridge.cc)
    if(HARDCHARGER_ANDROID_PLAY)
      target_compile_definitions(hardcharger_android PRIVATE HARDCHARGER_ANDROID_PLAY)
    endif()
    target_link_libraries(hardcharger_android PRIVATE hardcharger_embedded log)
    target_link_options(hardcharger_android PRIVATE "-Wl,-z,max-page-size=16384")
  endif()
  add_executable(hardcharger-embedded-smoke embedded/smoke_test.cc)
  target_link_libraries(hardcharger-embedded-smoke PRIVATE hardcharger_embedded chargewire_client)
  target_compile_options(hardcharger-embedded-smoke PRIVATE ${HARDCHARGER_WARNINGS})
  hardcharger_rpath(hardcharger-embedded-smoke)
  return()
endif()

add_executable(hardcharger-server src/main.cc)
if(WIN32)
  configure_file(src/version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/generated/version.rc" @ONLY)
  set(HARDCHARGER_ICON "${CMAKE_CURRENT_SOURCE_DIR}/../installer/hardcharger.ico")
  configure_file(src/icon.rc.in "${CMAKE_CURRENT_BINARY_DIR}/generated/icon.rc" @ONLY)
  target_sources(hardcharger-server PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/version.rc"
                                            "${CMAKE_CURRENT_BINARY_DIR}/generated/icon.rc")
endif()
target_link_libraries(hardcharger-server PRIVATE hardcharger_core hardcharger_notices)
target_compile_options(hardcharger-server PRIVATE ${HARDCHARGER_WARNINGS})
hardcharger_rpath(hardcharger-server)
hardcharger_cpu_check(hardcharger-server ${HARDCHARGER_CPU_SERVER_LEVEL})

# The same server with the tests' hooks, for the tests marked test_hooks on a build that ships
# without them: the two sources that have hooks are compiled once more with them, and every
# other object is the server's own. Built on request only (EXCLUDE_FROM_ALL), never installed
# or packaged. Compiled in the executable itself, the two are linked before hardcharger_core's
# archive, whose copies of them are then not taken (were they, the link fails on the duplicate
# symbols). Not as a separate OBJECT library: linked to hardcharger_core, that library would
# also compile the static DuckDB loader sources hardcharger_duckdb gives every target that
# links it, and the executable's own copies of them would then be duplicates (HARDCHARGER_STATIC).
# Only engine.cc and cluster_placement.cc read HARDCHARGER_TEST_HOOKS; main.cc ignores it.
if(NOT HARDCHARGER_TEST_HOOKS)
  add_executable(hardcharger-server-test-hooks EXCLUDE_FROM_ALL src/main.cc src/engine.cc src/cluster_placement.cc)
  target_compile_definitions(hardcharger-server-test-hooks PRIVATE HARDCHARGER_TEST_HOOKS=1)
  target_link_libraries(hardcharger-server-test-hooks PRIVATE hardcharger_core hardcharger_notices)
  target_compile_options(hardcharger-server-test-hooks PRIVATE ${HARDCHARGER_WARNINGS})
  hardcharger_rpath(hardcharger-server-test-hooks)
  hardcharger_cpu_check(hardcharger-server-test-hooks ${HARDCHARGER_CPU_SERVER_LEVEL})
endif()

# Unit tests of components that have no SQL surface of their own (googletest, at Chargewire's
# pin: declared above, before Chargewire). server/tests runs them through the per-file wrappers.
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
add_executable(hardcharger-unit-tests
  unit/account_privileges_test.cc
  unit/admission_test.cc
  unit/authority_key_test.cc
  unit/authz_gate_test.cc
  unit/snapshot_notification_test.cc
  unit/catalog_log_test.cc
  unit/cluster_test.cc
  unit/cluster_runtime_filter_test.cc
  unit/cluster_ndv_test.cc
  unit/exchange_test.cc
  unit/exchange_bench_test.cc
  unit/exchange_net_test.cc
  unit/exchange_object_test.cc
  unit/ducklake_calls_test.cc
  unit/prepared_rebind_test.cc
  unit/ducklake_plan_check_test.cc
  unit/extension_hint_test.cc
  unit/guards_test.cc
  unit/http_client_test.cc
  unit/ingest_test.cc
  unit/instrumentation_test.cc
  unit/log_level_test.cc
  unit/login_guard_test.cc
  unit/metrics_test.cc
  unit/name_changes_test.cc
  unit/parse_guard_test.cc
  unit/patterns_test.cc
  unit/plan_export_test.cc
  unit/plan_placement_test.cc
  unit/plan_shares_test.cc
  unit/iceberg_snapshot_test.cc
  unit/platform_test.cc
  unit/utf8_paths_test.cc
  unit/policy_exemption_test.cc
  unit/ranger_audit_sink_test.cc
  unit/ranger_client_test.cc
  unit/ranger_evaluator_test.cc
  unit/ranger_policy_set_test.cc
  unit/ranger_servicedef_test.cc
  unit/ranger_snapshot_test.cc
  unit/redaction_test.cc
  unit/store_test.cc
  unit/system_admin_test.cc
  unit/sensitive_paths_test.cc
  unit/storage_locations_test.cc
  unit/sql_lex_test.cc
  unit/sql_text_test.cc
  unit/startup_banner_test.cc
  unit/web_ui_test.cc)
target_link_libraries(hardcharger-unit-tests PRIVATE hardcharger_core GTest::gtest_main ZLIB::ZLIBSTATIC)
target_compile_definitions(hardcharger-unit-tests PRIVATE
                           HARDCHARGER_RANGER_SERVICEDEF="${CMAKE_CURRENT_SOURCE_DIR}/src/authz/ranger/servicedef-hardcharger.json")
hardcharger_rpath(hardcharger-unit-tests)
if(MSVC)
  # A PDB with public symbols, so a crash dump of the unit tests names its functions; a
  # link option only, so no object file (or compiler cache entry) changes.
  target_link_options(hardcharger-unit-tests PRIVATE /DEBUG /OPT:REF /OPT:ICF)
endif()

# A developer tool for the plan-based planner (tools/plan_harness.cc); not part of `all`.
add_executable(hardcharger-plan-harness EXCLUDE_FROM_ALL tools/plan_harness.cc)
target_include_directories(hardcharger-plan-harness PRIVATE unit)
target_link_libraries(hardcharger-plan-harness PRIVATE hardcharger_core)
hardcharger_rpath(hardcharger-plan-harness)

# The command-line client, `hardcharger`, from hardcharger_client (defined above).
add_executable(hardcharger-client client/main.cc)
set_target_properties(hardcharger-client PROPERTIES OUTPUT_NAME hardcharger)
if(WIN32)
  target_sources(hardcharger-client PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/icon.rc")
endif()
target_link_libraries(hardcharger-client PRIVATE hardcharger_client hardcharger_web hardcharger_notices)
target_compile_options(hardcharger-client PRIVATE ${HARDCHARGER_WARNINGS})
hardcharger_cpu_check(hardcharger-client ${HARDCHARGER_CPU_CLIENT_LEVEL})

# The client's tests: GizmoSQL 1.x's client test files, ported (client/tests/). They run
# against a real hardcharger-server, which server/tests starts and names in
# HARDCHARGER_TEST_CLIENT_* variables (test_interactive_client.py and friends).
add_executable(hardcharger-client-tests
  client/tests/client_config_test.cc
  client/tests/geometry_test.cc
  client/tests/variant_test.cc
  client/tests/interactive_client_test.cc)
target_link_libraries(hardcharger-client-tests PRIVATE hardcharger_client GTest::gtest_main)
target_compile_definitions(hardcharger-client-tests PRIVATE
                           HARDCHARGER_CLIENT_BINARY="$<TARGET_FILE:hardcharger-client>"
                           HARDCHARGER_VARIANT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/client/tests/data/variant.json")
add_dependencies(hardcharger-client-tests hardcharger-client)

install(TARGETS hardcharger-server hardcharger-client RUNTIME DESTINATION bin)
