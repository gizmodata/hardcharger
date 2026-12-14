// Cluster objects (design §6.6): what a statement creates that DuckDB keeps per process
// and every node of a cluster must have too: persistent secrets, attached catalogs,
// loaded extensions, and macros, views and types in a catalog that is
// not shared (the in-memory default, a local DuckDB file; a DuckLake stores its own).
// The node that ran such a statement records it (encrypted with the cluster's shared
// secret key, since a CREATE SECRET or an ATTACH carries credentials) in the cluster's
// store; every node replays new records in order, on join and on each heartbeat, through
// its own cluster port as the administrator, so the same gate sees them. A temporary
// object, a runtime setting, and anything in a shared catalog are not cluster objects.
#pragma once

#include <duckdb_v2.h>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sql_text.hpp"

namespace hardcharger {

struct ClusterObject {
  std::string kind;  // secret | catalog | extension | macro | view | type (legacy logs may contain setting)
  std::string name;  // the object's name as written (a catalog's alias, a setting's name)
  std::string sql;   // the statement, as the node ran it
  // A view, macro or type: its name's parts as written (lower case), whether the statement
  // makes it (CREATE) or drops it, and where the name is in `sql` ([name_begin, name_end)),
  // so the record can carry it as it resolved (QualifyClusterObject).
  std::vector<std::string> parts;
  bool creates = false;
  std::size_t name_begin = std::string::npos;
  std::size_t name_end = std::string::npos;
  // CREATE TYPE ... AS ENUM (<query>): where the parenthesized query is in `sql`, so the
  // record carries the labels it gave instead of the query.
  std::size_t enum_query_begin = std::string::npos;
  std::size_t enum_query_end = std::string::npos;
};

// `object`'s statement with its name written as `catalog`.`schema`.`name` (quoted), and an
// ENUM's query replaced by `enum_labels` (each a label, quoted here), when given.
std::string QualifiedClusterSql(const ClusterObject& object, const std::string& catalog, const std::string& schema,
                                const std::string& name, const std::optional<std::vector<std::string>>& enum_labels);

// What a statement's engine answers about its surroundings, for the classification.
struct ClusterObjectContext {
  // The type of an attached catalog ("duckdb", "ducklake", "postgres", ...), or "" if none.
  std::function<std::string(const std::string& catalog)> catalog_type;
  // The session's current catalog (where an unqualified name lands).
  std::function<std::string()> current_catalog;
};

// Whether a statement that just succeeded is a cluster object, and which: nullopt when
// it isn't (not DDL of that kind, temporary, or in a shared catalog).
std::optional<ClusterObject> ClassifyClusterObject(DUCKDB_V2_STATEMENT_TYPE type, const Piece& piece,
                                                   const ClusterObjectContext& context);

// The record's payload: AES-256-GCM under a key derived from the cluster's secret key, as
// "v1:" + base64(nonce || ciphertext || tag). Decrypt throws std::runtime_error on a
// payload another key made, or a damaged one.
std::string EncryptClusterPayload(std::string_view secret_key, std::string_view plaintext);
std::string DecryptClusterPayload(std::string_view secret_key, std::string_view payload);

}  // namespace hardcharger
