// The table a write statement writes into, as DuckDB's binder resolves the name the statement
// gives it, in the caller's session (src/plan/extract.cc). For the rest of the server, which does
// not include DuckDB's planner headers.
#pragma once

#include <duckdb_v2.h>

#include <stdexcept>
#include <string>

namespace hardcharger::plan {

struct WriteTarget {
  std::string catalog;  // the names as the catalog stores them
  std::string schema;
  std::string table;    // a CREATE TABLE's new table: as the statement writes it
};

// DuckDB refused to bind the statement (an ambiguous name, a missing table, a refused grant): the
// caller gets the same error from running it as written. what() is DuckDB's message.
class BindRefused : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The target of `sql`, one INSERT, CREATE TABLE ... AS, UPDATE, DELETE or MERGE statement
// without parameters, bound (not run) in the session of `connection`: its catalog, schema, search
// path and USE are the caller's, and DuckDB's own rules decide what `a.b` names (a catalog's
// table, or a schema's, or neither: ambiguous) and which stored table a name in another case is.
// Throws BindRefused when DuckDB does not bind it, and std::runtime_error for a statement that is
// not one write of a table without parameters.
WriteTarget BoundWriteTarget(duckdb_v2_connection_handle connection, const std::string& sql);

}  // namespace hardcharger::plan
