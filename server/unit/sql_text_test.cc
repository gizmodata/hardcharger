// Statement splitting and the commands Hardcharger handles before DuckDB parses SQL.
// Ports the splitter cases of GizmoSQL 1.x's tests/integration/test_init_sql_splitting.cpp
// (6 unit tests) to SplitStatements(), which splits with DuckDB's own tokenizer; the
// server case of that file is in server/tests/test_init_sql_splitting.py.
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "duckdb_v2.hpp"
#include "sql_text.hpp"
#include "internal_sql.hpp"
#include "duckdb_session.hpp"
#include <arrow/api.h>

using hardcharger::ParseKillSession;
using hardcharger::ParseSettingCommand;
using hardcharger::SettingCommand;
using hardcharger::SplitStatements;
using Statements = std::vector<std::string>;

namespace {

class SqlText : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    chargewire_duckdb::Call([](auto* e) { return duckdb_v2_environment_create(environment_.out(), e); });
    chargewire_duckdb::Call([](auto* e) {
      return duckdb_v2_instance_create_with_options(environment_.get(), nullptr, nullptr, 0, instance_.out(), e);
    });
    chargewire_duckdb::Call([](auto* e) { return duckdb_v2_connection_create(instance_.get(), connection_.out(), e); });
  }
  static void TearDownTestSuite() {
    connection_.reset();
    instance_.reset();
    environment_.reset();
  }

  Statements Split(const std::string& sql) {
    Statements out;
    for (const auto& piece : SplitStatements(connection_.get(), sql)) out.emplace_back(piece.text);
    return out;
  }
  std::optional<SettingCommand> Setting(const std::string& sql) {
    sql_ = sql;
    auto pieces = SplitStatements(connection_.get(), sql_);
    if (pieces.size() != 1) return std::nullopt;
    return ParseSettingCommand(pieces[0]);
  }
  std::optional<hardcharger::ClusterSettingCommand> ClusterSetting(const std::string& sql) {
    sql_ = sql;
    auto pieces = SplitStatements(connection_.get(), sql_);
    if (pieces.size() != 1) return std::nullopt;
    return hardcharger::ParseClusterSettingCommand(pieces[0]);
  }
  std::optional<std::string> Kill(const std::string& sql) {
    sql_ = sql;
    auto pieces = SplitStatements(connection_.get(), sql_);
    if (pieces.size() != 1) return std::nullopt;
    return ParseKillSession(pieces[0]);
  }

  static inline chargewire_duckdb::Environment environment_;
  static inline chargewire_duckdb::Instance instance_;
  static inline chargewire_duckdb::Connection connection_;
  std::string sql_;
};

}  // namespace

TEST_F(SqlText, SplitsOnTopLevelSemicolons) {
  EXPECT_EQ(Split("SELECT 1; SELECT 2;"), (Statements{"SELECT 1", "SELECT 2"}));
  EXPECT_EQ(Split("  SELECT 1  \n;\n SELECT 2"), (Statements{"SELECT 1", "SELECT 2"}));
  EXPECT_EQ(Split(";;  ;"), Statements{});
  EXPECT_EQ(Split(""), Statements{});
}

TEST_F(SqlText, SemicolonInStringLiteralDoesNotSplit) {
  EXPECT_EQ(Split("SELECT 'a;b'; SELECT 'it''s;x'"), (Statements{"SELECT 'a;b'", "SELECT 'it''s;x'"}));
  EXPECT_EQ(Split(R"(SELECT E'a\';b'; SELECT 2)"), (Statements{R"(SELECT E'a\';b')", "SELECT 2"}));
}

TEST_F(SqlText, SemicolonInQuotedIdentifierDoesNotSplit) {
  EXPECT_EQ(Split(R"(CREATE TABLE "a;b" (x INT); SELECT 1)"), (Statements{R"(CREATE TABLE "a;b" (x INT))", "SELECT 1"}));
  EXPECT_EQ(Split(R"(SELECT 1 AS "q""; x")"), (Statements{R"(SELECT 1 AS "q""; x")"}));
}

TEST_F(SqlText, SemicolonInCommentsDoesNotSplit) {
  // Comments around a statement are not part of its text; comments inside it are.
  EXPECT_EQ(Split("SELECT 1; -- setup; done\nSELECT 2"), (Statements{"SELECT 1", "SELECT 2"}));
  EXPECT_EQ(Split("SELECT /* a; b */ 1; SELECT 2"), (Statements{"SELECT /* a; b */ 1", "SELECT 2"}));
  EXPECT_EQ(Split("SELECT /* x /* y; */ z; */ 1"), (Statements{"SELECT /* x /* y; */ z; */ 1"}));
  EXPECT_EQ(Split("SELECT 1; -- the end;"), (Statements{"SELECT 1"}));
  EXPECT_EQ(Split("/* only; a comment */"), Statements{});
}

TEST_F(SqlText, SemicolonInDollarQuotedStringDoesNotSplit) {
  EXPECT_EQ(Split("SELECT $$a;b$$; SELECT 2"), (Statements{"SELECT $$a;b$$", "SELECT 2"}));
  EXPECT_EQ(Split("SELECT $fn$ x; $$ y; $fn$; SELECT 2"), (Statements{"SELECT $fn$ x; $$ y; $fn$", "SELECT 2"}));
  // $1 / $name parameters are not dollar quotes.
  EXPECT_EQ(Split("SELECT $1; SELECT $name; SELECT 3"), (Statements{"SELECT $1", "SELECT $name", "SELECT 3"}));
}

TEST_F(SqlText, UnterminatedQuoteRunsToTheEnd) {
  EXPECT_EQ(Split("SELECT 'oops; SELECT 2"), (Statements{"SELECT 'oops; SELECT 2"}));
}

TEST_F(SqlText, SettingCommands) {
  auto set = Setting("SET hardcharger.query_timeout = 5");
  ASSERT_TRUE(set);
  EXPECT_EQ(set->name, "query_timeout");
  EXPECT_EQ(set->value, "5");
  EXPECT_EQ(set->scope, SettingCommand::Scope::kAutomatic);

  set = Setting("set global HardCharger.Query_Log_Level to 'DEBUG'");
  ASSERT_TRUE(set);
  EXPECT_EQ(set->name, "query_log_level");
  EXPECT_EQ(set->value, "DEBUG");
  EXPECT_EQ(set->scope, SettingCommand::Scope::kGlobal);

  set = Setting("SET SESSION hardcharger.query_tag = '{\"a\": 1}'");
  ASSERT_TRUE(set);
  EXPECT_EQ(set->value, "{\"a\": 1}");
  EXPECT_EQ(set->scope, SettingCommand::Scope::kSession);

  set = Setting("RESET hardcharger.query_timeout");
  ASSERT_TRUE(set);
  EXPECT_TRUE(set->reset);

  EXPECT_FALSE(Setting("SET memory_limit = '1GB'"));
  EXPECT_FALSE(Setting("SET search_path = 'hardcharger.main'"));
}

TEST_F(SqlText, KillSessionCommands) {
  const std::string id = "1b4e28ba-2fa1-11d2-883f-0016d3cca427";
  EXPECT_EQ(Kill("KILL SESSION '" + id + "'"), id);
  EXPECT_EQ(Kill("kill session \"" + id + "\""), id);
  EXPECT_EQ(Kill("Kill Session " + id), id);
  EXPECT_EQ(Kill("KILL SESSION '" + id + "';"), id);
  EXPECT_EQ(Kill("KILL SESSION"), std::string());
  EXPECT_FALSE(Kill("SELECT 'KILL SESSION x'"));
  // Every form the command takes, and what is not one.
  EXPECT_EQ(Kill("kill  session\t\"" + id + "\" "), id);
  EXPECT_EQ(Kill("KILL SESSION s_abc-DEF_123"), "s_abc-DEF_123");
  EXPECT_EQ(Kill("KILL SESSION 'a' 'b'"), std::string());
  EXPECT_EQ(Kill("KILL SESSION 'a''b'"), std::string());
  EXPECT_EQ(Kill("KILL SESSION a b"), std::string());
  EXPECT_EQ(Kill("KILL SESSION a.b"), std::string());
  EXPECT_EQ(Kill("KILL /* c */ SESSION 'a'"), std::string());
  EXPECT_EQ(Kill("KILL SESSION''"), std::string());
  // A statement of any length is read in one pass (a regular expression read this text
  // before: on libstdc++, megabytes of white space after the words recursed once per byte).
  const std::string long_id(2 * 1024 * 1024, 'x');
  EXPECT_EQ(Kill("KILL SESSION" + std::string(16 * 1024 * 1024, ' ') + "'" + id + "'"), id);
  EXPECT_EQ(Kill("KILL SESSION '" + long_id + "'"), long_id);
  EXPECT_EQ(Kill("KILL SESSION " + long_id), long_id);
  EXPECT_EQ(Kill("KILL SESSION " + long_id + " ;x"), std::nullopt);  // (two statements: not one command)
}

TEST_F(SqlText, InternalFilenameBindsPreservePredicatesAndReuseValues) {
  const std::string sql = "SELECT filename, COALESCE(filename NOT IN ('a''b.parquet', '雪.parquet'), TRUE) AS takes "
                          "FROM (VALUES ('a''b.parquet'), ('雪.parquet'), ('other'), (NULL)) AS f(filename) "
                          "WHERE filename IN ('a''b.parquet', '雪.parquet') OR filename IS NULL";
  const auto bound = hardcharger::BindInternalSql(connection_.get(), sql);
  ASSERT_TRUE(bound.parameters.is_object());
  EXPECT_EQ(bound.parameters.as_object().size(), 2);
  EXPECT_NE(bound.sql.find("NOT IN ($hc_file_1, $hc_file_2)"), std::string::npos);
  chargewire_duckdb::DuckDBSession session(instance_.get(), 1024);
  const auto original = session.Execute(sql, {}).rows->ToTable().ValueOrDie();
  const auto actual = session.Execute(bound.sql, bound.parameters).rows->ToTable().ValueOrDie();
  EXPECT_TRUE(original->Equals(*actual));
}

TEST_F(SqlText, BinaryFilenameBindsRequireLiteralLists) {
  const std::string sql =
      "SELECT filename COLLATE \"binary\" IN ('a', 'á''hardcharger_cluster_node()'), "
      "filename COLLATE \"binary\" NOT IN ('a')";
  const auto bound = hardcharger::BindInternalSql(connection_.get(), sql);
  ASSERT_TRUE(bound.parameters.is_object());
  EXPECT_EQ(bound.parameters.as_object().size(), 2);
  EXPECT_EQ(bound.PinnedSql("node-c"),
            "SELECT filename COLLATE \"binary\" IN ($hc_file_1, $hc_file_2), "
            "filename COLLATE \"binary\" NOT IN ($hc_file_1)");
  for (const auto* other :
       {"SELECT filename COLLATE nocase IN ('a')", "SELECT filename COLLATE \"binary\" IN ('a', upper('b'))",
        "SELECT 'filename COLLATE \"binary\" IN (''a'')' /* filename COLLATE \"binary\" IN ('a') */"}) {
    const auto untouched = hardcharger::BindInternalSql(connection_.get(), other);
    EXPECT_TRUE(untouched.parameters.is_null());
    EXPECT_EQ(untouched.sql, other);
  }
}

TEST_F(SqlText, RetryPinsOnlyUnquotedCallsAfterBindingRangeBoundaries) {
  const std::string untouched =
      ",'hardcharger_cluster_node()', \"hardcharger_cluster_node()\", $q$hardcharger_cluster_node()$q$, "
      "prefix_hardcharger_cluster_node(), x.hardcharger_cluster_node() /* hardcharger_cluster_node() */ "
      "-- hardcharger_cluster_node()\n";
  const auto bound = hardcharger::BindInternalSql(
      connection_.get(),
      "SELECT HARDCHARGER_CLUSTER_NODE(), filename COLLATE \"binary\" < '雪''hardcharger_cluster_node()', "
      "hardcharger_cluster_node(), filename COLLATE \"binary\" >= '雪''hardcharger_cluster_node()'" +
          untouched);
  ASSERT_TRUE(bound.parameters.is_object());
  ASSERT_EQ(bound.parameters.as_object().size(), 1);
  EXPECT_EQ(bound.parameters.as_object().at("hc_file_1").as_string(), "雪'hardcharger_cluster_node()");
  EXPECT_EQ(bound.PinnedSql("it's-c"),
            "SELECT 'it''s-c', filename COLLATE \"binary\" < $hc_file_1, "
            "'it''s-c', filename COLLATE \"binary\" >= $hc_file_1" +
                untouched);
  const auto literal = hardcharger::BindInternalSql(connection_.get(), "SELECT 1" + untouched);
  EXPECT_TRUE(literal.node_calls.empty());
  EXPECT_EQ(literal.PinnedSql("node-b"), literal.sql);
  const auto prior = hardcharger::BindInternalSql(connection_.get(), "SELECT $1, hardcharger_cluster_node()");
  EXPECT_TRUE(prior.parameters.is_null());
  EXPECT_EQ(prior.PinnedSql("node-b"), "SELECT $1, 'node-b'");
}

TEST_F(SqlText, InternalBindsRespectSqlBoundariesAndNestedSql) {
  const std::string nested = "SELECT * FROM read_parquet('a.parquet') WHERE filename IN ('a.parquet')";
  const auto bound = hardcharger::BindInternalSql(connection_.get(),
      "SELECT * FROM hardcharger_cluster_fragments($body$" + nested + "$body$, 'a,b')");
  EXPECT_EQ(bound.sql, "SELECT * FROM hardcharger_cluster_fragments($hc_sql_1, 'a,b')");
  EXPECT_EQ(bound.parameters.as_object().at("hc_sql_1").as_string(), nested);
  const auto copy = hardcharger::BindInternalSql(connection_.get(),
      "COPY (SELECT * FROM read_parquet(['a.parquet', 'b.parquet'])) TO 'c.parquet' (FORMAT parquet)");
  ASSERT_TRUE(copy.parameters.is_object());
  EXPECT_EQ(copy.parameters.as_object().size(), 3);
  const auto untouched = hardcharger::BindInternalSql(connection_.get(),
      "SELECT '$hc_file_1', 'filename IN (''a'')' -- filename IN ('b')");
  EXPECT_TRUE(untouched.parameters.is_null());
  EXPECT_TRUE(hardcharger::BindInternalSql(connection_.get(), "SELECT * FROM read_parquet($path)").parameters.is_null());
  EXPECT_TRUE(hardcharger::BindInternalSql(connection_.get(), "SELECT 1; SELECT * FROM read_parquet('a')").parameters.is_null());
}

TEST_F(SqlText, InternalParameterCaptureRedactsAndBoundsOnlyTheSnapshot) {
  const auto bound = hardcharger::BindInternalSql(connection_.get(),
      "SELECT * FROM read_parquet('https://u:secret@example.test/a.parquet?password=hidden')");
  ASSERT_TRUE(bound.parameters.is_object());
  EXPECT_NE(bound.parameters.as_object().begin()->value().as_string().find("secret"), std::string::npos);
  const auto captured = boost::json::serialize(hardcharger::InternalParameters(bound));
  EXPECT_EQ(captured.find("secret"), std::string::npos);
  EXPECT_EQ(captured.find("hidden"), std::string::npos);
  hardcharger::InternalStatement large{"SELECT $hc_file_1"};
  large.parameters = boost::json::object{{"hc_file_1", std::string(5000, 'x')}};
  const auto snapshot = hardcharger::InternalParameters(large);
  EXPECT_TRUE(snapshot[0].as_object().at("truncated").as_bool());
  EXPECT_EQ(large.parameters.as_object().at("hc_file_1").as_string().size(), 5000);
  large.parameters = boost::json::object{{"hc_file_1", std::string(4095, 'x') + "湖.parquet"}};
  const auto unicode = hardcharger::InternalParameters(large);
  EXPECT_EQ(unicode[0].as_object().at("value").as_string(), std::string(4095, 'x') + "…");
  EXPECT_NO_THROW(boost::json::parse(boost::json::serialize(unicode)));
}

TEST_F(SqlText, ClusterSettingSuffixUsesTokensAndRequiresExplicitGlobal) {
  for (const auto* sql : {"SET GLOBAL threads = 4 ON CLUSTER", "reset global threads on cluster",
                           "SET GLOBAL hardcharger.cluster_spill_directory TO '/nvme/ON CLUSTER' ON /*comment*/ CLUSTER;",
                           "SET GLOBAL threads = 2 /* ON CLUSTER */ ON CLUSTER -- tail"}) {
    auto command = ClusterSetting(sql);
    ASSERT_TRUE(command) << sql;
    EXPECT_TRUE(command->error.empty()) << command->error;
    EXPECT_FALSE(command->sql.empty());
  }
  EXPECT_EQ(ClusterSetting("SET GLOBAL threads = 4 ON CLUSTER")->sql, "SET GLOBAL threads = 4 ");
  for (const auto* sql : {"SET threads=4 ON CLUSTER", "SET SESSION threads=4 ON CLUSTER",
                           "RESET threads ON CLUSTER", "SET GLOBAL threads ON CLUSTER",
                           "SET GLOBAL threads= ON CLUSTER", "RESET GLOBAL threads=4 ON CLUSTER",
                           "SET GLOBAL ON CLUSTER"}) {
    auto command = ClusterSetting(sql);
    ASSERT_TRUE(command) << sql;
    EXPECT_FALSE(command->error.empty()) << sql;
  }
  for (const auto* sql : {"SET GLOBAL threads = 4", "SET GLOBAL search_path = 'ON CLUSTER'",
                           "SET GLOBAL search_path = $$ON CLUSTER$$", "SELECT 1 AS cluster",
                           "SET GLOBAL threads=4 /* ON CLUSTER */", "SET GLOBAL search_path = \"ON CLUSTER\""}) {
    EXPECT_FALSE(ClusterSetting(sql)) << sql;
  }
}
