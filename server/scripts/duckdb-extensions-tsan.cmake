# Local source-build configuration. DuckDB's public extension modules are not TSan-instrumented: their
# invisible atomics otherwise produce false races in the instrumented engine.
if(NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=thread")
  message(FATAL_ERROR "The extension fixture is only for ThreadSanitizer builds")
endif()
# Reuse the pinned extension sources and static dependency linkage from iOS, but keep
# native extension loading capabilities. Spatial still uses the signed runtime module.
# Load the base extensions first: DuckLake asks for parquet_scan during initialization.
# Otherwise its autoload can download Parquet and initialize HTTP/secrets before the
# linked Parquet extension is reached, unlike the production native build.
include("${CMAKE_CURRENT_LIST_DIR}/duckdb-extensions.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/duckdb-extensions-ios.cmake")
set(DUCKDB_CAPABILITIES "httplib;loadable_extensions" CACHE STRING "" FORCE)
# The tests' TPC-DS fixture (cluster_harness.tpcds_data: INSTALL tpcds; CALL dsdgen) would otherwise
# download DuckDB's published, uninstrumented tpcds module: its task scheduling inlined there is invisible
# to TSan and was reported as a race on the instrumented engine's side. Built in here, with TSan's flags.
duckdb_extension_load(tpcds)
duckdb_extension_statically_link(tpcds)
