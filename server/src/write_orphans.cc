#include "write_orphans.hpp"

#include <duckdb.hpp>
#include <duckdb/common/file_system.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/connection.hpp>

#include <openssl/sha.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>

#include "cluster.hpp"
#include "duckdb_sql.hpp"
#include "logging.hpp"
#include "runtime.hpp"
#include "sql_text.hpp"
#include "platform.hpp"

namespace hardcharger {

namespace dd = duckdb;

namespace {

std::string_view LastPart(std::string_view path) {
  const auto slash = path.find_last_of("/\\");
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// A connection of the server's own on the instance `connection` belongs to: no session's access
// control is bound to it.
dd::Connection ServerConnection(duckdb_v2_connection_handle connection) {
  return dd::Connection(*dd::capiv2::Convert(connection)->context->db);
}

}  // namespace

bool IsDistributedWriteFile(std::string_view path) {
  const std::string_view name = LastPart(path);
  // hc-<statement id>-<node>.parquet; statement ids are q_<lower case letters and digits>.
  if (!name.starts_with("hc-q_") || !name.ends_with(".parquet")) return false;
  return name.find("..") == std::string_view::npos;
}

std::string DistributedWriteTableKey(std::string_view schema, std::string_view table) {
  const std::string material = std::string(schema) + "\n" + std::string(table);
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(material.data()), material.size(), digest);
  static const char* digits = "0123456789abcdef";
  std::string key;
  for (std::size_t i = 0; i < 16; ++i) {
    key.push_back(digits[digest[i] >> 4]);
    key.push_back(digits[digest[i] & 15]);
  }
  return key;
}

std::string DistributedWriteFile(std::string_view data_path, std::string_view table_key, std::string_view statement_id,
                                 std::string_view node) {
  if (data_path.empty() || node.empty() || statement_id.size() < 3 || !statement_id.starts_with("q_")) return {};
  if (table_key.size() != 32) return {};
  for (const char c : table_key) {
    if (!((c >= 'a' && c <= 'f') || (c >= '0' && c <= '9'))) return {};
  }
  for (const char c : statement_id.substr(2)) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return {};
  }
  auto plain = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
  };
  // A node's name as it is when it can name a file part on every file system and in a URL;
  // otherwise '~' and its bytes in hex (no plain name holds a '~').
  std::string part(node);
  if (!std::all_of(node.begin(), node.end(), plain) || node.find("..") != std::string_view::npos) {
    static const char* digits = "0123456789abcdef";
    part = "~";
    for (const unsigned char c : node) {
      part.push_back(digits[c >> 4]);
      part.push_back(digits[c & 15]);
    }
  }
  std::string path(data_path);
  if (path.back() != '/' && path.back() != '\\') path += '/';
  return path + "hardcharger-writes/" + std::string(table_key) + "/hc-" + std::string(statement_id) + "-" + part + ".parquet";
}

bool RemoveLakeFile(duckdb_v2_connection_handle connection, const std::string& path) {
  auto own = ServerConnection(connection);
  bool gone = false;
  own.context->RunFunctionInTransaction([&] {
    auto& fs = dd::FileSystem::GetFileSystem(*own.context);
    fs.TryRemoveFile(path);
    gone = !fs.FileExists(path);
  });
  return gone;
}

std::vector<WrittenFile> ReadWrittenFiles(duckdb_v2_connection_handle connection, const std::vector<std::string>& files) {
  std::vector<WrittenFile> read(files.size());
  std::vector<std::thread> readers;
  readers.reserve(files.size());
  for (std::size_t n = 0; n < files.size(); ++n) {
    readers.emplace_back([&, n] {
      try {
        auto own = ServerConnection(connection);
        const std::string file = SqlLiteral(files[n]);
        auto result = own.Query("SELECT (SELECT num_rows FROM parquet_file_metadata(" + file + "))::VARCHAR, "
                                "(SELECT string_agg(column_name || ' ' || column_type, ', ') "
                                "FROM (DESCRIBE SELECT * FROM read_parquet(" + file + ")))");
        if (result->HasError()) {
          read[n].error = result->GetError();
          return;
        }
        auto chunk = result->Fetch();
        if (!chunk || chunk->size() == 0) {
          read[n].error = "no answer";
          return;
        }
        const auto rows = chunk->GetValue(0, 0);
        const auto columns = chunk->GetValue(1, 0);
        read[n].rows = rows.IsNull() ? std::string() : rows.ToString();
        read[n].columns = columns.IsNull() ? std::string() : columns.ToString();
      } catch (const std::exception& e) {
        read[n].error = e.what();
      }
    });
  }
  for (auto& reader : readers) reader.join();
  return read;
}

std::string WriteLakeIdentity(duckdb_v2_connection_handle connection, const std::string& catalog) {
  auto own = ServerConnection(connection);
  auto where = own.Query("SELECT path FROM duckdb_databases() WHERE type = 'ducklake' AND database_name = " + SqlLiteral(catalog));
  if (where->HasError()) throw std::runtime_error(where->GetError());
  auto chunk = where->Fetch();
  if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) return {};
  const std::string metadata = chunk->GetValue(0, 0).ToString();
  auto data = own.Query("SELECT value FROM " + SqlIdentifier("__ducklake_metadata_" + catalog) +
                        ".ducklake_metadata WHERE key = 'data_path'");
  std::string data_path;
  if (!data->HasError()) {
    if (auto row = data->Fetch(); row && row->size() > 0 && !row->GetValue(0, 0).IsNull()) data_path = row->GetValue(0, 0).ToString();
  }
  const std::string material = "hardcharger write lake v1\n" + metadata + "\n" + data_path;
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(material.data()), material.size(), digest);
  static const char* digits = "0123456789abcdef";
  std::string id;
  for (const unsigned char c : digest) {
    id.push_back(digits[c >> 4]);
    id.push_back(digits[c & 15]);
  }
  return id;
}

OrphanSweep SweepDistributedWriteOrphans(duckdb_v2_connection_handle connection, std::chrono::seconds lease,
                                         const WriteJournal& journal, WriteSweepCatalogs& catalogs) {
  OrphanSweep sweep;
  auto guard = catalogs.TrySweep();
  if (!guard.owns_lock()) {
    Log(LogLevel::kDebug, "deferred the distributed write sweep during a catalog change");
    return sweep;
  }
  auto lines = [](const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < text.size()) {
      const auto end = text.find('\n', at);
      out.push_back(text.substr(at, end == std::string::npos ? std::string::npos : end - at));
      if (end == std::string::npos) break;
      at = end + 1;
    }
    return out;
  };
  std::vector<std::string> lakes, writable;
  try {
    lakes = lines(chargewire_duckdb::QueryText(
        connection, "SELECT coalesce(string_agg(database_name, chr(10) ORDER BY database_name), '') FROM duckdb_databases() "
                    "WHERE type = 'ducklake'"));
    writable = lines(chargewire_duckdb::QueryText(
        connection, "SELECT coalesce(string_agg(database_name, chr(10) ORDER BY database_name), '') FROM duckdb_databases() "
                    "WHERE type = 'ducklake' AND NOT readonly"));
  } catch (const std::exception& e) {
    sweep.errors.push_back(std::string("the lakes: ") + e.what());
    return sweep;
  }
  // Every attached lake's data path (read-only ones too: their files are theirs), in one spelling.
  auto spelled = [](std::string path) {
    if (path.find("://") == std::string::npos) {
      std::error_code ec;
      const auto canonical = std::filesystem::weakly_canonical(PathFromUtf8(path), ec);
      if (!ec) path = Utf8Path(canonical);
    }
    if (!path.empty() && path.back() != '/') path += '/';
    return path;
  };
  std::map<std::string, std::string> data_paths;  // lake -> its data path
  for (const auto& lake : lakes) {
    if (catalogs.Changing()) return sweep;
    try {
      const std::string path = chargewire_duckdb::QueryText(
          connection, "SELECT value FROM " + SqlIdentifier("__ducklake_metadata_" + lake) + ".ducklake_metadata WHERE key = 'data_path'");
      if (!path.empty()) data_paths[lake] = spelled(path);
    } catch (const std::exception& e) {
      sweep.errors.push_back("lake " + lake + ": its data path: " + e.what());
    }
  }
  // If any attached lake has an unknown data path its files cannot be excluded.
  if (data_paths.size() != lakes.size()) return sweep;
  for (const auto& lake : writable) {
    if (catalogs.Changing()) return sweep;
    ++sweep.lakes;
    const auto own = data_paths.find(lake);
    if (own == data_paths.end()) continue;  // no data path known: nothing is swept there
    // Another lake whose data path is this one's, or lies inside it: a file there may be that lake's.
    std::vector<std::string> others;
    for (const auto& [name, path] : data_paths) {
      if (name != lake && path.starts_with(own->second)) others.push_back(path);
    }
    // The files this cluster's writes into this very lake journaled and never committed nor took
    // back: the only ones the sweep may take. (A lake sharing the data path of one this node has
    // not attached, another cluster's, finds none of that lake's files here.)
    std::map<std::string, std::string> journaled;  // spelled -> as journaled
    std::set<std::string> long_ago;                 // spelled: journaled more than twice the lease ago
    try {
      const std::string identity = WriteLakeIdentity(connection, lake);
      const auto files = identity.empty() || !journal.journaled ? std::nullopt : journal.journaled(identity, lease);
      if (!files) {
        sweep.errors.push_back("lake " + lake + ": no write journal (the cluster has no store): nothing is swept");
        continue;
      }
      for (const auto& file : *files) journaled[spelled(file)] = file;
      if (const auto settled = journal.journaled(identity, 2 * lease)) {
        for (const auto& file : *settled) long_ago.insert(spelled(file));
      }
    } catch (const std::exception& e) {
      sweep.errors.push_back("lake " + lake + ": the write journal: " + e.what());
      continue;
    }
    // A journaled file that is not there, journaled more than twice the lease ago, is forgotten (its
    // write ended first, or took it back); a younger one may still land (a node still writing).
    for (auto it = journaled.begin(); it != journaled.end();) {
      if (catalogs.Changing()) return sweep;
      bool there = true;
      try {
        auto own_connection = ServerConnection(connection);
        own_connection.context->RunFunctionInTransaction(
            [&] { there = dd::FileSystem::GetFileSystem(*own_connection.context).FileExists(it->second); });
      } catch (const std::exception&) {
        there = true;  // unknown: kept
      }
      if (!there && long_ago.contains(it->first) && journal.forget) {
        journal.forget(it->second, 2 * lease);
        it = journaled.erase(it);
      } else if (!there) {
        it = journaled.erase(it);  // not there yet: nothing to remove, the entry stays
      } else {
        ++it;
      }
    }
    if (journaled.empty()) continue;
    // DuckLake's own list of the files in the lake's data path that no snapshot references,
    // last modified before the lease began. Asked twice, the second time after the first
    // answered, and only what both list is removed: one listing reads the catalog at its
    // start and the directory after, so a write that commits in between, its files older
    // than the lease by then, would be listed though committed. The second listing's catalog
    // has that commit; a commit after the second began came after the first listing, which
    // saw its files then (they are a commit's only once it commits) as no older than the lease.
    const std::string ask = "SELECT coalesce(string_agg(path, chr(10)), '') FROM ducklake_delete_orphaned_files(" +
                            SqlLiteral(lake) + ", dry_run => true, older_than => now() - INTERVAL '" +
                            std::to_string(lease.count()) + " seconds')";
    std::vector<std::string> listed;
    try {
      if (catalogs.Changing()) return sweep;
      const auto first = lines(chargewire_duckdb::QueryText(connection, ask));
      if (first.empty() || (first.size() == 1 && first.front().empty())) continue;
      if (catalogs.Changing()) return sweep;
      const auto second = lines(chargewire_duckdb::QueryText(connection, ask));
      const std::set<std::string> again(second.begin(), second.end());
      for (const auto& path : first) {
        if (again.contains(path)) listed.push_back(path);
      }
    } catch (const std::exception& e) {
      sweep.errors.push_back("lake " + lake + ": " + e.what());
      continue;
    }
    for (const auto& path : listed) {
      if (catalogs.Changing()) return sweep;
      if (!IsDistributedWriteFile(path)) continue;
      // Only a distributed write's file in this lake's own directory for them, and in no other lake's data path.
      const std::string where = spelled(path);
      if (!where.starts_with(own->second + "hardcharger-writes/")) continue;
      const auto entry = journaled.find(where);
      if (entry == journaled.end()) continue;  // no write of this cluster's into this lake wrote it
      if (std::any_of(others.begin(), others.end(), [&](const std::string& other) { return where.starts_with(other); })) {
        sweep.errors.push_back("lake " + lake + ": " + path + " is also in another lake's data path; it is not swept");
        continue;
      }
      try {
        if (RemoveLakeFile(connection, path)) {
          ++sweep.removed;
          sweep.removed_paths.push_back(path);
          // Its entry goes as one whose file is not there would (a write still running, or that
          // failed since, keeps it).
          if (journal.forget) journal.forget(entry->second, 2 * lease);
        } else {
          sweep.errors.push_back("lake " + lake + ": " + path + " is still there");
        }
      } catch (const std::exception& e) {
        sweep.errors.push_back("lake " + lake + ": " + path + ": " + e.what());
      }
    }
  }
  return sweep;
}

WriteOrphanSweeper::WriteOrphanSweeper(Runtime& runtime, duckdb_v2_instance_handle instance, std::chrono::seconds lease)
    : runtime_(runtime), instance_(instance), lease_(lease) {}

WriteOrphanSweeper::~WriteOrphanSweeper() { Stop(); }

void WriteOrphanSweeper::Start() {
  thread_ = std::thread([this] { Run(); });
}

void WriteOrphanSweeper::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void WriteOrphanSweeper::Run() {
  const auto every = std::clamp<std::chrono::seconds>(lease_ / 4, std::chrono::seconds(1), std::chrono::hours(1));
  std::unique_lock lock(mutex_);
  while (!stopping_) {
    // The first sweep one interval after the start: the lakes are attached (replayed) by then.
    wake_.wait_for(lock, every, [this] { return stopping_; });
    if (stopping_) break;
    lock.unlock();
    try {
      if (runtime_.cluster != nullptr && runtime_.cluster->RankAmongLive().first == 0 && runtime_.cluster->HasExpiredWrites(lease_)) {
        chargewire_duckdb::Connection connection;
        chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance_, connection.out(), err); });
        WriteJournal journal;
        journal.journaled = [this](const std::string& lake, std::chrono::seconds older_than) {
          return runtime_.cluster->JournaledWrites(lake, older_than);
        };
        journal.forget = [this](const std::string& file, std::chrono::seconds only_older_than) {
          runtime_.cluster->ForgetWriteFile(file, only_older_than);
        };
        const OrphanSweep sweep = SweepDistributedWriteOrphans(connection.get(), lease_, journal, runtime_.write_sweep_catalogs);
        if (sweep.removed > 0) {
          std::string paths;
          for (const auto& path : sweep.removed_paths) paths += (paths.empty() ? "" : ", ") + path;
          Log(LogLevel::kInfo, "removed the files of distributed writes that never committed",
              {{"files", std::to_string(sweep.removed)}, {"paths", paths}});
        }
        for (const auto& error : sweep.errors) {
          Log(LogLevel::kWarning, "the sweep of distributed writes' files could not finish", {{"error", error}});
        }
      }
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "the sweep of distributed writes' files failed", {{"error", e.what()}});
    }
    lock.lock();
  }
}

}  // namespace hardcharger
