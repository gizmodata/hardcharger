#include "settings.hpp"
#include "local_cluster.hpp"

#include <arrow/api.h>
#include <boost/json.hpp>

#include <algorithm>

#include "engine.hpp"
#include "catalog_log.hpp"
#include "instrumentation.hpp"
#include "version.hpp"
#include "redact.hpp"

namespace hardcharger {

namespace {

using chargewire::Error;
using chargewire::ErrorCode;

std::string Upper(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::toupper(c); });
  return text;
}

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
  return text;
}

[[noreturn]] void Invalid(const std::string& message) { throw Error(ErrorCode::kSqlError, message, "22023"); }

int64_t ParseSetInt(const std::optional<std::string>& value, const std::string& name, int64_t minimum = 0) {
  if (!value) Invalid(name + " needs a value");
  try {
    std::size_t used = 0;
    const int64_t parsed = std::stoll(*value, &used);
    if (used == value->size()) {
      if (parsed < minimum) Invalid(name + " must be at least " + std::to_string(minimum) + ", not " + *value);
      return parsed;
    }
  } catch (const Error&) {
    throw;
  } catch (const std::exception&) {
  }
  Invalid("Invalid value for " + name + ": '" + *value + "' is not a whole number");
}

int64_t AdmissionTimeout(const std::optional<std::string>& value) {
  const auto seconds = ParseSetInt(value, "distribution_admission_timeout");
  if (seconds > 2147483647) Invalid("distribution_admission_timeout exceeds 2147483647 seconds");
  return seconds;
}

bool ParseSetBool(const std::optional<std::string>& value, const std::string& name) {
  if (!value) Invalid(name + " needs a value");
  const std::string v = Lower(*value);
  if (v == "true" || v == "1" || v == "t" || v == "yes" || v == "on") return true;
  if (v == "false" || v == "0" || v == "f" || v == "no" || v == "off") return false;
  Invalid("Invalid value for " + name + ": '" + *value + "' is not true or false");
}

LogLevel ParseSetLevel(const std::optional<std::string>& value, const std::string& name) {
  if (!value) Invalid(name + " needs a value");
  try {
    return ParseLogLevel(*value);
  } catch (const std::exception&) {
    Invalid("Invalid value for " + name + ": '" + *value + "' (use DEBUG, INFO, WARNING or ERROR)");
  }
}

std::string ValidJsonTag(const std::optional<std::string>& value, const std::string& name) {
  if (!value || value->empty()) return {};
  boost::system::error_code ec;
  const auto parsed = boost::json::parse(*value, ec);
  if (ec || !parsed.is_object()) Invalid("Invalid JSON for " + name + ": " + *value + " (it must be a JSON object)");
  return *value;
}

std::string Bool(bool value) { return value ? "true" : "false"; }

std::string RedactedUrls(const std::vector<std::string>& values) {
  boost::json::array urls;
  for (const auto& value : values) urls.emplace_back(RedactCredentials(value));
  return boost::json::serialize(urls);
}

std::string DistributionName(int mode) { return mode == 0 ? "off" : mode == 2 ? "force" : mode == 3 ? "cluster" : "auto"; }

int ParseDistribution(const std::string& value) {
  std::string v = value;
  for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (v == "off") return 0;
  if (v == "auto") return 1;
  if (v == "force") return 2;
  // The cluster or nothing: auto's choice, but a statement auto would keep on one node fails
  // instead of running there (the cluster's side of a race against one node).
  if (v == "cluster") return 3;
  throw Error(ErrorCode::kSqlError, "hardcharger.distribution must be auto, off, force or cluster, not '" + value + "'", "22023");
}

std::string ProfileModeName(int mode) { return mode == 2 ? "detailed" : mode == 1 ? "standard" : "off"; }

int ParseProfileMode(const std::string& value) {
  const std::string v = Lower(value);
  if (v == "off") return 0;
  if (v == "standard") return 1;
  if (v == "detailed") return 2;
  Invalid("Invalid value for capture_query_profile: '" + value + "' (use off, standard or detailed)");
}

const char* ScopeName(SettingScope scope) {
  switch (scope) {
    case SettingScope::kSession: return "SESSION";
    case SettingScope::kGlobal: return "GLOBAL";
    case SettingScope::kSessionOrGlobal: return "SESSION_OR_GLOBAL";
    case SettingScope::kStartup: return "STARTUP";
  }
  return "";
}

std::string FlagOf(const std::string& option) {
  std::string flag = "--" + option;
  std::replace(flag.begin(), flag.end(), '_', '-');
  return flag;
}

std::vector<Setting> Build() {
  std::vector<Setting> s;
  using O = std::optional<std::string>;
  // Every default comes from the configuration's own defaults (and, for an option whose
  // default is "automatic", the same resolution the runtime applies), so the
  // default_value column is the value a server started without options has.
  static const Config kDefaults;
  auto number = [](int64_t value) { return std::to_string(value); };

  s.push_back({.name = "query_timeout",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "INTEGER",
               .option = "query_timeout_seconds",
               .default_value = number(kDefaults.query_timeout_seconds),
               .description = "Statement timeout in seconds (0: none). A request's Chargewire-Statement-Timeout wins.",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().query_timeout;
                 return v ? O(std::to_string(*v)) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O { return std::to_string(r.query_timeout_seconds.load()); },
               .set_session = [](Session& x, const O& v) {
                 std::optional<int64_t> value;
                 if (v) value = ParseSetInt(v, "query_timeout");
                 x.UpdateSettings([&](Session::Settings& s) { s.query_timeout = value; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 r.query_timeout_seconds = v ? ParseSetInt(v, "query_timeout") : r.config.query_timeout_seconds;
               }});
  s.push_back({.name = "idle_in_transaction_session_timeout",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "INTEGER",
               .option = "idle_in_transaction_session_timeout",
               .default_value = number(kDefaults.idle_in_transaction_session_timeout),
               .description = "Seconds a session may hold a transaction open with nothing running and no "
                              "request before it is ended and the transaction rolled back (0: never), as "
                              "PostgreSQL's setting of the same name. SESSION sets this session's; GLOBAL "
                              "every session that hasn't set its own.",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().idle_in_transaction_session_timeout;
                 return v ? O(std::to_string(*v)) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O {
                 return std::to_string(r.idle_in_transaction_session_timeout.load());
               },
               .set_session = [](Session& x, const O& v) {
                 std::optional<int64_t> value;
                 if (v) value = ParseSetInt(v, "idle_in_transaction_session_timeout");
                 x.UpdateSettings([&](Session::Settings& s) { s.idle_in_transaction_session_timeout = value; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 r.idle_in_transaction_session_timeout = v ? ParseSetInt(v, "idle_in_transaction_session_timeout")
                                                           : r.config.idle_in_transaction_session_timeout;
               }});
  s.push_back({.name = "query_log_level",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "VARCHAR",
               .option = "query_log_level",
               .default_value = Upper(kDefaults.query_log_level),
               .description = "Level of statement log lines (DEBUG, INFO, WARNING, ERROR).",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().query_log_level;
                 return v ? O(Upper(std::string(LogLevelName(*v)))) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O { return Upper(std::string(LogLevelName(r.query_log_level))); },
               .set_session = [](Session& x, const O& v) {
                 std::optional<LogLevel> value;
                 if (v) value = ParseSetLevel(v, "query_log_level");
                 x.UpdateSettings([&](Session::Settings& s) { s.query_log_level = value; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 r.query_log_level = v ? ParseSetLevel(v, "query_log_level") : ParseLogLevel(r.config.query_log_level);
               }});
  s.push_back({.name = "capture_query_profile",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "VARCHAR",
               .option = "capture_query_profile",
               .default_value = kDefaults.capture_query_profile,
               .description = "Record DuckDB's query profile with each execution in instrumentation "
                              "(off, standard, detailed).",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().capture_query_profile;
                 return v ? O(ProfileModeName(*v)) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O { return ProfileModeName(r.capture_query_profile); },
               .set_session = [](Session& x, const O& v) {
                 std::optional<int> mode;
                 if (v) mode = ParseProfileMode(*v);
                 x.UpdateSettings([&](Session::Settings& s) { s.capture_query_profile = mode; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 r.capture_query_profile = v ? ParseProfileMode(*v) : (r.config.capture_query_profile == "detailed" ? 2
                                                                       : r.config.capture_query_profile == "standard" ? 1
                                                                                                                      : 0);
               }});
  s.push_back({.name = "distribution",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "VARCHAR",
               .option = "cluster_distribution",
               .default_value = kDefaults.cluster_distribution,
               .description = "Run a statement across the cluster's nodes when the planner can (auto), never "
                              "(off), or fail one it can't (force).",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().distribution;
                 return v ? O(DistributionName(*v)) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O { return DistributionName(r.distribution.load()); },
               .set_session = [](Session& x, const O& v) {
                 std::optional<int> mode;
                 if (v) mode = ParseDistribution(*v);
                 x.UpdateSettings([&](Session::Settings& s) { s.distribution = mode; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 const int mode = v ? ParseDistribution(*v) : ParseDistribution(r.config.cluster_distribution);
                 // 'cluster' is the race's own session mode ("the cluster or nothing"): for every
                 // session it would refuse whatever stays on one node (SELECT 42, the catalog calls).
                 if (mode == 3) {
                   throw Error(ErrorCode::kSqlError,
                               "hardcharger.distribution 'cluster' is a session setting; SET GLOBAL takes auto, off or force",
                               "22023");
                 }
                 r.distribution = mode;
               }});
  s.push_back({.name = "exchange_bloom_max_bytes",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "INTEGER",
               .option = "cluster_exchange_bloom_max_bytes",
               .default_value = number(kDefaults.cluster_exchange_bloom_max_bytes),
               .description = "Maximum bytes per exchange Bloom filter, rounded down to a power of two.",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().exchange_bloom_max_bytes;
                 return v ? O(std::to_string(*v)) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O { return std::to_string(r.exchange_bloom_max_bytes.load()); },
               .set_session = [](Session& x, const O& v) {
                 std::optional<int64_t> value;
                 if (v) value = ParseSetInt(v, "exchange_bloom_max_bytes");
                 if (value && !ValidBloomMaxBytes(*value)) throw Error(ErrorCode::kSqlError, "hardcharger.exchange_bloom_max_bytes must be between 8192 and 67108864", "22023");
                 x.UpdateSettings([&](Session::Settings& s) { s.exchange_bloom_max_bytes = value; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 const int64_t value = v ? ParseSetInt(v, "exchange_bloom_max_bytes") : r.config.cluster_exchange_bloom_max_bytes;
                 if (!ValidBloomMaxBytes(value)) throw Error(ErrorCode::kSqlError, "hardcharger.exchange_bloom_max_bytes must be between 8192 and 67108864", "22023");
                 r.exchange_bloom_max_bytes = value;
               }});
  s.push_back(
      {.name = "distribution_admission_timeout",
       .scope = SettingScope::kSessionOrGlobal,
       .input_type = "INTEGER",
       .option = "cluster_distribution_admission_timeout",
       .default_value = number(kDefaults.cluster_distribution_admission_timeout),
       .description =
           "Seconds a statement can wait for distributed capacity across all nodes and attempts (0: unlimited).",
       .get_session = [](const Session& x) -> O {
         auto v = x.settings().distribution_admission_timeout;
         return v ? O(std::to_string(*v)) : std::nullopt;
       },
       .get_global = [](const Runtime& r) -> O { return std::to_string(r.distribution_admission_timeout.load()); },
       .set_session =
           [](Session& x, const O& v) {
             std::optional<int64_t> seconds;
             if (v) seconds = AdmissionTimeout(v);
             x.UpdateSettings([&](Session::Settings& s) { s.distribution_admission_timeout = seconds; });
           },
       .set_global =
           [](Runtime& r, const O& v) {
             r.distribution_admission_timeout =
                 v ? AdmissionTimeout(v) : r.config.cluster_distribution_admission_timeout;
           }});
  s.push_back(
      {.name = "race_delay_ms",
       .scope = SettingScope::kSession,
       .input_type = "INTEGER",
       .default_value = "1000",
       .description = "With distribution 'auto', an aggregating statement starts on this node alone and the distributed plan joins "
                      "the race after this many milliseconds; the first to finish answers (-1: no race, 0: both at once).",
       .get_session = [](const Session& x) -> O {
         auto v = x.settings().race_delay_ms;
         return v ? O(std::to_string(*v)) : std::nullopt;
       },
       .set_session =
           [](Session& x, const O& v) {
             std::optional<int64_t> delay;
             if (v) delay = ParseSetInt(v, "race_delay_ms", -1);
             if (delay && (*delay < -1 || *delay > 600000))
               throw Error(ErrorCode::kSqlError, "race_delay_ms must be between -1 and 600000", "22023");
             x.UpdateSettings([&](Session::Settings& s) { s.race_delay_ms = delay; });
           }});
  s.push_back(
      {.name = "race_min_rows",
       .scope = SettingScope::kSession,
       .input_type = "BIGINT",
       .default_value = "1000000",
       .description = "A statement whose scans read fewer rows than this (by the optimizer's "
                      "estimate) runs on this node alone, with no race: the cluster can't win it.",
       .get_session = [](const Session& x) -> O {
         auto v = x.settings().race_min_rows;
         return v ? O(std::to_string(*v)) : std::nullopt;
       },
       .set_session =
           [](Session& x, const O& v) {
             std::optional<int64_t> rows;
             if (v) rows = ParseSetInt(v, "race_min_rows");
             if (rows && *rows < 0) throw Error(ErrorCode::kSqlError, "race_min_rows must be 0 or more", "22023");
             x.UpdateSettings([&](Session::Settings& s) { s.race_min_rows = rows; });
           }});
  s.push_back({.name = "race_max_rows",
               .scope = SettingScope::kSession,
               .input_type = "BIGINT",
               .default_value = number(kDefaultRaceMaxRows),
               .description = "Above this estimated number of rows before scan filters, skip the race and compare "
                              "distributed and single-node costs (0 disables the upper bound).",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().race_max_rows;
                 return v ? O(std::to_string(*v)) : std::nullopt;
               },
               .set_session =
                   [](Session& x, const O& v) {
                     std::optional<int64_t> rows;
                     if (v) rows = ParseSetInt(v, "race_max_rows");
                     if (rows && *rows < 0)
                       throw Error(ErrorCode::kSqlError, "race_max_rows must be 0 or more", "22023");
                     x.UpdateSettings([&](Session::Settings& s) { s.race_max_rows = rows; });
                   }});
  s.push_back(
      {.name = "stage_retries",
       .scope = SettingScope::kSession,
       .input_type = "INTEGER",
       .default_value = "2",
       .description = "How many times a distributed SELECT whose node was lost (killed, frozen "
                      "past cluster_node_timeout_seconds, cut off) runs again without it, at the same snapshot, before it "
                      "fails naming the nodes (0: never).",
       .get_session = [](const Session& x) -> O {
         auto v = x.settings().stage_retries;
         return v ? O(std::to_string(*v)) : std::nullopt;
       },
       .set_session =
           [](Session& x, const O& v) {
             std::optional<int64_t> retries;
             if (v) retries = ParseSetInt(v, "stage_retries");
             if (retries && (*retries < 0 || *retries > 10))
               throw Error(ErrorCode::kSqlError, "stage_retries must be between 0 and 10", "22023");
             x.UpdateSettings([&](Session::Settings& s) { s.stage_retries = retries; });
           }});
  s.push_back({.name = "exchange_bloom",
               .scope = SettingScope::kSession,
               .input_type = "BOOLEAN",
               .default_value = "true",
               .description = "Bloom-filter the big side of an exchanged join by the other side's keys before its rows travel.",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().exchange_bloom;
                 return v ? O(Bool(*v)) : std::nullopt;
               },
               .set_session = [](Session& x, const O& v) {
                 std::optional<bool> value;
                 if (v) value = ParseSetBool(v, "exchange_bloom");
                 x.UpdateSettings([&](Session::Settings& s) { s.exchange_bloom = value; });
               }});
  s.push_back({.name = "ndv_estimates",
               .scope = SettingScope::kSession,
               .input_type = "BOOLEAN",
               .default_value = "true",
               .description = "Estimate a distributed statement's joins and GROUP BYs over lake tables from distinct-count sketches of their key columns.",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().ndv_estimates;
                 return v ? O(Bool(*v)) : std::nullopt;
               },
               .set_session = [](Session& x, const O& v) {
                 std::optional<bool> value;
                 if (v) value = ParseSetBool(v, "ndv_estimates");
                 x.UpdateSettings([&](Session::Settings& s) { s.ndv_estimates = value; });
               }});
  s.push_back({.name = "ndv_background",
               .scope = SettingScope::kSession,
               .input_type = "BOOLEAN",
               .default_value = "true",
               .description = "With ndv_estimates: take missing sketches behind the statement (it plans with DuckDB's estimates meanwhile) instead of before planning it.",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().ndv_background;
                 return v ? O(Bool(*v)) : std::nullopt;
               },
               .set_session = [](Session& x, const O& v) {
                 std::optional<bool> value;
                 if (v) value = ParseSetBool(v, "ndv_background");
                 x.UpdateSettings([&](Session::Settings& s) { s.ndv_background = value; });
               }});
  s.push_back({.name = "bypass_queue",
               .scope = SettingScope::kSession,
               .input_type = "BOOLEAN",
               .default_value = "false",
               .description = "Skip the statement queue for this session (admins only may turn it on).",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().bypass_queue;
                 return v ? O(Bool(*v)) : std::nullopt;
               },
               .set_session = [](Session& x, const O& v) {
                 std::optional<bool> value;
                 if (v) value = ParseSetBool(v, "bypass_queue");
                 // A non-admin must never lift its own queueing.
                 if (value.value_or(false) && !x.admin()) {
                   throw Error(ErrorCode::kPermissionDenied, "Only admin users may set hardcharger.bypass_queue = true");
                 }
                 x.UpdateSettings([&](Session::Settings& s) { s.bypass_queue = value; });
               }});
  for (const char* tag : {"session_tag", "query_tag"}) {
    const std::string name = tag;
    const bool session_tag = name == "session_tag";
    s.push_back({.name = name,
                 .scope = SettingScope::kSession,
                 .input_type = "VARCHAR",
                 .description = session_tag ? "JSON object tagging this session in instrumentation."
                                            : "JSON object tagging this session's statements in instrumentation.",
                 .get_session = [session_tag](const Session& x) -> O {
                   const auto settings = x.settings();
                   const std::string& v = session_tag ? settings.session_tag : settings.query_tag;
                   return v.empty() ? std::nullopt : O(v);
                 },
                 .set_session = [name, session_tag](Session& x, const O& v) {
                   const std::string value = ValidJsonTag(v, name);
                   x.UpdateSettings([&](Session::Settings& s) { (session_tag ? s.session_tag : s.query_tag) = value; });
                   if (session_tag) x.RecordSessionTag();
                 }});
  }
  s.push_back({.name = "max_concurrent_statements",
               .scope = SettingScope::kGlobal,
               .input_type = "INTEGER",
               .option = "max_concurrent_statements",
               .default_value = number(kDefaults.max_concurrent_statements),
               .description = "Statements that run at once; more wait in the queue (0: no queue).",
               .get_global = [](const Runtime& r) -> O { return std::to_string(r.admission.Limit()); },
               .set_global = [](Runtime& r, const O& v) {
                 r.admission.SetLimit(v ? ParseSetInt(v, "max_concurrent_statements") : r.config.max_concurrent_statements);
               }});
  s.push_back({.name = "max_queued_statements",
               .scope = SettingScope::kGlobal,
               .input_type = "INTEGER",
               .option = "max_queued_statements",
               .default_value = number(kDefaults.max_queued_statements),
               .description = "Statements that may wait for a slot (-1: 8 x max_concurrent_statements; 0: unbounded).",
               .get_global = [](const Runtime& r) -> O { return std::to_string(r.admission.MaxQueued()); },
               .set_global = [](Runtime& r, const O& v) {
                 r.admission.SetMaxQueued(v ? ParseSetInt(v, "max_queued_statements", -1)
                                            : r.config.max_queued_statements);
               }});
  s.push_back({.name = "max_queue_wait",
               .scope = SettingScope::kSessionOrGlobal,
               .input_type = "INTEGER",
               .option = "max_queue_wait",
               .default_value = number(EffectiveMaxQueueWait(kDefaults.max_queue_wait)),
               .description = "Seconds a statement may wait in the queue (0: forever).",
               .get_session = [](const Session& x) -> O {
                 auto v = x.settings().max_queue_wait;
                 return v ? O(std::to_string(*v)) : std::nullopt;
               },
               .get_global = [](const Runtime& r) -> O { return std::to_string(r.admission.DefaultMaxQueueWaitSeconds()); },
               .set_session = [](Session& x, const O& v) {
                 std::optional<int64_t> value;
                 if (v) value = ParseSetInt(v, "max_queue_wait");
                 x.UpdateSettings([&](Session::Settings& s) { s.max_queue_wait = value; });
               },
               .set_global = [](Runtime& r, const O& v) {
                 r.admission.SetDefaultMaxQueueWaitSeconds(v ? ParseSetInt(v, "max_queue_wait")
                                                             : EffectiveMaxQueueWait(r.config.max_queue_wait));
               }});
  s.push_back({.name = "graceful_shutdown",
               .scope = SettingScope::kGlobal,
               .input_type = "BOOLEAN",
               .option = "graceful_shutdown",
               .default_value = Bool(kDefaults.graceful_shutdown),
               .description = "On the first stop signal, let running statements finish (false: stop at once). "
                              "Takes effect at the next signal.",
               .get_global = [](const Runtime& r) -> O { return Bool(r.graceful_shutdown); },
               .set_global = [](Runtime& r, const O& v) {
                 r.graceful_shutdown = v ? ParseSetBool(v, "graceful_shutdown") : r.config.graceful_shutdown;
               }});
  s.push_back({.name = "shutdown_grace_period_seconds",
               .scope = SettingScope::kGlobal,
               .input_type = "INTEGER",
               .option = "shutdown_grace_period_seconds",
               .default_value = number(kDefaults.shutdown_grace_period_seconds),
               .description = "How long a graceful shutdown waits for running statements (0: forever); "
                              "also during a shutdown.",
               .get_global = [](const Runtime& r) -> O { return std::to_string(r.shutdown_grace_period_seconds.load()); },
               .set_global = [](Runtime& r, const O& v) {
                 r.shutdown_grace_period_seconds =
                     v ? ParseSetInt(v, "shutdown_grace_period_seconds") : r.config.shutdown_grace_period_seconds;
               }});

  // Fixed at startup: listed so clients can read them; SET says where to change them.
  auto startup = [&](Setting setting) {
    setting.scope = SettingScope::kStartup;
    s.push_back(std::move(setting));
  };
  auto config_value = [](auto getter) {
    return [getter](const Runtime& r) -> O { return getter(r); };
  };
  startup({.name = "max_sql_nesting", .input_type = "INTEGER", .option = "max_sql_nesting",
           .default_value = number(SqlNestingLimit(kDefaults)),
           .description = "The deepest nesting a statement may have: DuckDB's max_expression_depth, which no "
                          "session can raise past it (default: what the statement threads' 8 MB stacks take, 1000).",
           .get_global = config_value([](const Runtime& r) { return std::to_string(SqlNestingLimit(r.config)); })});
  startup({.name = "max_joined_tables", .input_type = "INTEGER", .option = "max_joined_tables",
           .default_value = number(kDefaults.max_joined_tables),
           .description = "The most tables one FROM clause may join (all of a statement's together: eight times as many); a "
                          "statement that joins more is refused before DuckDB plans it (0: no limit).",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.max_joined_tables); })});
  startup({.name = "enable_sql_auto_complete", .input_type = "BOOLEAN", .option = "enable_sql_auto_complete",
           .default_value = Bool(kDefaults.enable_sql_auto_complete),
           .description = "DuckDB's autocomplete functions (sql_auto_complete and its siblings) run, for administrators "
                          "only; off, they are refused to everyone.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.enable_sql_auto_complete); })});
  startup({.name = "max_sessions", .input_type = "INTEGER", .option = "max_sessions",
           .default_value = number(kDefaults.max_sessions),
           .description = "Most non-admin sessions at once; more get too_many_sessions (0: unlimited).",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.max_sessions); })});
  startup({.name = "session_idle_timeout", .input_type = "INTEGER", .option = "session_idle_timeout",
           .default_value = number(kDefaults.session_idle_timeout),
           .description = "Seconds an idle session lives (0: forever).",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.session_idle_timeout); })});
  startup({.name = "version", .input_type = "VARCHAR", .description = "Server version (as HARDCHARGER_VERSION()).",
           .get_global = config_value([](const Runtime&) { return std::string(kVersion); })});
  startup({.name = "read_only", .input_type = "BOOLEAN", .option = "read_only",
           .default_value = Bool(kDefaults.read_only),
           .description = "Database opened read-only: every write is refused.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.read_only); })});
  startup({.name = "max_header_bytes", .input_type = "INTEGER", .option = "max_header_bytes",
           .default_value = number(kDefaults.max_header_bytes), .description = "Largest request header block accepted, in bytes.",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.max_header_bytes); })});
  startup({.name = "max_ingest_message_bytes", .input_type = "INTEGER", .option = "max_ingest_message_bytes",
           .default_value = number(kDefaults.max_ingest_message_bytes),
           .description = "Maximum wire bytes per Arrow ingest message and total expanded buffer bytes per batch.",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.max_ingest_message_bytes); })});
  startup({.name = "memory_limit", .input_type = "VARCHAR", .option = "memory_limit",
           .description = "DuckDB memory_limit (empty: DuckDB's default).",
           .get_global = config_value([](const Runtime& r) { return r.config.memory_limit; })});
  startup({.name = "storage_version", .input_type = "VARCHAR", .option = "storage_version",
           .description = "DuckDB storage version for new databases (empty: DuckDB's default).",
           .get_global = config_value([](const Runtime& r) { return r.config.storage_version; })});
  startup({.name = "allow_unsigned_extensions", .input_type = "BOOLEAN", .option = "allow_unsigned_extensions",
           .default_value = Bool(kDefaults.allow_unsigned_extensions),
           .description = "DuckDB may load unsigned extensions.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.allow_unsigned_extensions); })});
  startup({.name = "admin_bypass_queue_default", .input_type = "BOOLEAN", .option = "admin_bypass_queue_default",
           .default_value = Bool(kDefaults.admin_bypass_queue_default), .description = "Admin sessions skip the statement queue by default.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.admin_bypass_queue_default); })});
  startup({.name = "health_check_interval_seconds", .input_type = "INTEGER", .option = "health_check_interval_seconds",
           .default_value = number(kDefaults.health_check_interval_seconds), .description = "Seconds between background health checks.",
           .get_global = config_value(
               [](const Runtime& r) { return std::to_string(r.config.health_check_interval_seconds); })});
  startup({.name = "health_check_staleness_seconds", .input_type = "INTEGER",
           .option = "health_check_staleness_seconds",
           .default_value = number(EffectiveHealthCheckStaleness(kDefaults)),
           .description = "Age at which the last health check no longer counts.",
           .get_global = config_value(
               [](const Runtime& r) { return std::to_string(r.config.health_check_staleness_seconds); })});
  startup({.name = "auth_log_level", .input_type = "VARCHAR", .option = "auth_log_level",
           .default_value = Upper(kDefaults.auth_log_level),
           .description = "Level of sign-in log lines.",
           .get_global = config_value([](const Runtime& r) { return Upper(r.config.auth_log_level); })});
  startup({.name = "session_log_level", .input_type = "VARCHAR", .option = "session_log_level",
           .default_value = Upper(kDefaults.session_log_level),
           .description = "Level of session log lines.",
           .get_global = config_value([](const Runtime& r) { return Upper(r.config.session_log_level); })});
  startup({.name = "instance_id", .input_type = "VARCHAR",
           .description = "This server process's UUID (as HARDCHARGER_CURRENT_INSTANCE()).",
           .get_global = config_value([](const Runtime& r) { return r.instance_id; })});
  startup({.name = "cluster_id", .input_type = "VARCHAR", .option = "cluster_id", .description = "UUID shared by the replicas of one cluster (empty when unset).",
           .get_global = config_value([](const Runtime& r) { return r.config.cluster_id; })});
  // Reports whether this server is a cluster member, not the option alone: the option
  // defaults to true, but a server without a cluster_port runs standalone.
  startup({.name = "cluster_enabled", .input_type = "BOOLEAN", .option = "cluster_enabled",
           .default_value = Bool(false),
           .description = "Whether this server is a cluster member: the cluster_enabled option is true and "
                          "cluster_port is nonzero. Setting the option to false preserves cluster settings but "
                          "runs standalone; restart required.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.cluster != nullptr); })});
  startup({.name = "cluster_role", .input_type = "VARCHAR", .option = "cluster_role",
           .default_value = kDefaults.cluster_role,
           .description = "Configured node role: coordinator, worker or both. Restart required.",
           .get_global = config_value([](const Runtime& r) { return r.config.cluster_role; })});
  startup({.name = "local_cluster", .input_type = "INTEGER", .option = "local_cluster",
           .default_value = number(kDefaults.local_cluster),
           .description = "Nodes of the cluster this server runs on this machine for trying distributed queries "
                          "(0: off). Restart required.",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.local_cluster); })});
  startup({.name = "local_cluster_directory", .input_type = "VARCHAR", .option = "local_cluster_directory",
           .description = "Where the local cluster keeps its certificates, workers' files and sample data (empty when off).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) {
             return r.config.local_cluster_plan ? r.config.local_cluster_plan->directory.string() : std::string();
           })});
  startup({.name = "enable_metrics", .input_type = "BOOLEAN", .option = "enable_metrics",
           .default_value = Bool(kDefaults.enable_metrics),
           .description = "Runtime metrics are collected and served (/metrics, hardcharger_metrics()).",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.enable_metrics); })});
  startup({.name = "instance_tag", .input_type = "VARCHAR", .option = "instance_tag", .description = "JSON object recorded with this instance.",
           .get_global = config_value([](const Runtime& r) { return r.config.instance_tag; })});
  startup({.name = "enable_instrumentation", .input_type = "BOOLEAN", .option = "enable_instrumentation",
           .default_value = Bool(kDefaults.enable_instrumentation), .description = "Sessions, statements and executions are recorded.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return Bool(r.instrumentation != nullptr); })});
  startup({.name = "instrumentation_catalog", .input_type = "VARCHAR", .option = "instrumentation_catalog",
           .description = "Catalog of the instrumentation tables (empty when instrumentation is off).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) {
             return r.instrumentation ? r.instrumentation->catalog() : std::string();
           })});
  startup({.name = "instrumentation_schema", .input_type = "VARCHAR", .option = "instrumentation_schema",
           .description = "Schema of the instrumentation tables (empty when instrumentation is off).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) {
             return r.instrumentation ? r.instrumentation->schema() : std::string();
           })});
  startup({.name = "enable_catalog_logging", .input_type = "BOOLEAN", .option = "enable_catalog_logging",
           .default_value = Bool(kDefaults.enable_catalog_logging), .description = "Log lines are also written to a logs table.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return Bool(r.catalog_log != nullptr); })});
  startup({.name = "log_catalog", .input_type = "VARCHAR", .option = "log_catalog", .description = "Catalog of the logs table (empty when catalog logging is off).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) {
             return r.catalog_log ? r.catalog_log->catalog() : std::string();
           })});
  startup({.name = "log_schema", .input_type = "VARCHAR", .option = "log_schema", .description = "Schema of the logs table (empty when catalog logging is off).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) {
             return r.catalog_log ? r.catalog_log->schema() : std::string();
           })});
  // Additional operational configuration: fixed at startup, with topology visible only to admins.
  startup({.name = "cluster_node_name", .input_type = "VARCHAR", .option = "cluster_node_name",
           .default_value = kDefaults.cluster_node_name,
           .description = "Configured node name (empty: use the host name when joining).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.cluster_node_name; })});
  startup({.name = "cluster_port", .input_type = "INTEGER", .option = "cluster_port",
           .default_value = number(kDefaults.cluster_port),
           .description = "Configured node-to-node listener port (0: none; dormant when cluster_enabled is false).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_port); })});
  startup({.name = "cluster_advertise_url", .input_type = "VARCHAR", .option = "cluster_advertise_url",
           .default_value = kDefaults.cluster_advertise_url,
           .description = "Configured URL peers use for this node (empty: derive from the host and cluster port).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return RedactCredentials(r.config.cluster_advertise_url); })});
  startup({.name = "cluster_client_url", .input_type = "VARCHAR", .option = "cluster_client_url",
           .default_value = kDefaults.cluster_client_url,
           .description = "Configured URL clients use to read this node's result shares (empty: through the coordinator).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return RedactCredentials(r.config.cluster_client_url); })});
  startup({.name = "cluster_peers", .input_type = "VARCHAR", .option = "cluster_peers",
           .default_value = RedactedUrls(kDefaults.cluster_peers),
           .description = "Configured static peer URLs as a JSON array; credential values are redacted.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return RedactedUrls(r.config.cluster_peers); })});
  startup({.name = "cluster_heartbeat_seconds", .input_type = "INTEGER", .option = "cluster_heartbeat_seconds",
           .default_value = number(kDefaults.cluster_heartbeat_seconds),
           .description = "Seconds between cluster heartbeats and membership reads.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_heartbeat_seconds); })});
  startup({.name = "cluster_exchange_port", .input_type = "INTEGER", .option = "cluster_exchange_port",
           .default_value = number(kDefaults.cluster_exchange_port),
           .description = "Port of this node's exchange connections (0: any free port).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_exchange_port); })});
  startup({.name = "cluster_exchange_mode", .input_type = "VARCHAR", .option = "cluster_exchange_mode",
           .default_value = kDefaults.cluster_exchange_mode,
           .description = "How exchanged rows travel: direct, object_store or auto.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.cluster_exchange_mode; })});
  startup({.name = "cluster_exchange_location", .input_type = "VARCHAR", .option = "cluster_exchange_location",
           .default_value = "",
           .description = "URL prefix or shared directory of object_store exchanges.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return RedactCredentials(r.config.cluster_exchange_location); })});
  startup({.name = "cluster_exchange_object_wait_seconds", .input_type = "INTEGER", .option = "cluster_exchange_object_wait_seconds",
           .default_value = number(kDefaults.cluster_exchange_object_wait_seconds),
           .description = "Seconds a consuming stage waits for the producing stage's objects.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_exchange_object_wait_seconds); })});
  startup({.name = "cluster_exchange_object_retention_hours", .input_type = "INTEGER", .option = "cluster_exchange_object_retention_hours",
           .default_value = number(kDefaults.cluster_exchange_object_retention_hours),
           .description = "Hours after which the sweeper removes leftover exchange prefixes.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_exchange_object_retention_hours); })});
  s.push_back({.name = "cluster_spill_directory", .scope = SettingScope::kGlobal,
               .input_type = "VARCHAR", .option = "cluster_spill_directory", .default_value = "",
               .description = "Parent for private distributed spill files on this node (empty: server scratch). Changes require no retained stages; RESET restores startup configuration.",
               .admin_only = true,
               .get_global = [](const Runtime& r) -> O { return r.stages.spill_root(); },
               .set_global = [](Runtime& r, const O& v) {
                 if (!r.set_cluster_spill_directory) throw Error(ErrorCode::kSqlError, "spill storage is not initialized");
                 try { r.set_cluster_spill_directory(v ? *v : r.config.cluster_spill_directory); }
                 catch (const std::exception& e) { throw Error(ErrorCode::kSqlError, e.what()); }
               }});
  startup({.name = "cluster_stage_memory_bytes", .input_type = "INTEGER", .option = "cluster_stage_memory_bytes",
           .default_value = number(kDefaults.cluster_stage_memory_bytes),
           .description = "Cap in bytes on the staged rows a node holds in the engine's buffer pool (0: none, the memory limit is the limit); excess spills to cluster_spill_directory.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_stage_memory_bytes); })});
  startup({.name = "cluster_stream_idle_seconds", .input_type = "INTEGER", .option = "cluster_stream_idle_seconds",
           .default_value = number(kDefaults.cluster_stream_idle_seconds),
           .description = "Seconds a node keeps a result stream another node reads without that node taking any of it.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_stream_idle_seconds); })});
  startup({.name = "cluster_node_timeout_seconds", .input_type = "INTEGER", .option = "cluster_node_timeout_seconds",
           .default_value = number(kDefaults.cluster_node_timeout_seconds),
           .description = "Seconds a node that others wait for may not answer on its cluster port, or send nothing on its exchange connections, before they give it up.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_node_timeout_seconds); })});
  startup({.name = "cluster_write_orphan_lease_seconds", .input_type = "INTEGER", .option = "cluster_write_orphan_lease_seconds",
           .default_value = number(kDefaults.cluster_write_orphan_lease_seconds),
           .description = "Seconds after which the files of a distributed INSERT or CREATE TABLE AS that never committed are removed from the lake; a write taking over half of it fails.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.cluster_write_orphan_lease_seconds); })});
  startup({.name = "cluster_identity_source", .input_type = "VARCHAR", .option = "cluster_identity_source",
           .default_value = kDefaults.cluster_identity_source,
           .description = "Where node certificates carry their identity: san_uri or subject_cn.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.cluster_identity_source; })});
  startup({.name = "cluster_insecure_peers", .input_type = "BOOLEAN", .option = "cluster_insecure_peers",
           .default_value = Bool(kDefaults.cluster_insecure_peers),
           .description = "Allow plaintext cluster peers authenticated by the shared token key (development only).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.cluster_insecure_peers); })});
  startup({.name = "max_result_partitions", .input_type = "INTEGER", .option = "max_result_partitions",
           .default_value = number(kDefaults.max_result_partitions),
           .description = "Maximum result partitions offered to a client (1: never split).",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.max_result_partitions); })});
  startup({.name = "result_batch_rows", .input_type = "INTEGER", .option = "result_batch_rows",
           .default_value = number(kDefaults.result_batch_rows),
           .description = "Rows per Arrow result batch.",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.result_batch_rows); })});
  startup({.name = "result_retention_seconds", .input_type = "INTEGER", .option = "result_retention_seconds",
           .default_value = number(kDefaults.result_retention_seconds),
           .description = "Seconds a retained result remains readable after statement completion.",
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.result_retention_seconds); })});
  startup({.name = "default_catalog", .input_type = "VARCHAR", .option = "default_catalog",
           .default_value = kDefaults.default_catalog,
           .description = "Configured starting catalog for new sessions (empty: inherit the startup SQL/database context).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.default_catalog; })});
  startup({.name = "default_schema", .input_type = "VARCHAR", .option = "default_schema",
           .default_value = kDefaults.default_schema,
           .description = "Configured starting schema for new sessions (empty: use the selected catalog's default schema).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.default_schema; })});
  startup({.name = "host", .input_type = "VARCHAR", .option = "host",
           .default_value = kDefaults.host,
           .description = "Configured client listener address.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.host; })});
  startup({.name = "port", .input_type = "INTEGER", .option = "port",
           .default_value = number(kDefaults.port),
           .description = "Configured client listener port.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.port); })});
  startup({.name = "health_port", .input_type = "INTEGER", .option = "health_port",
           .default_value = number(kDefaults.health_port),
           .description = "Configured plaintext health listener port (0: none).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.health_port); })});
  startup({.name = "web_ui", .input_type = "BOOLEAN", .option = "web_ui",
           .default_value = Bool(kDefaults.web_ui),
           .description = "Serve the embedded Web UI on the client listener.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.web_ui); })});
  startup({.name = "web_ui_remote_servers", .input_type = "BOOLEAN", .option = "web_ui_remote_servers",
           .default_value = Bool(kDefaults.web_ui_remote_servers),
           .description = "Allow Web UI connections to other servers through this server's relay.",
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.web_ui_remote_servers); })});
  startup({.name = "metrics_port", .input_type = "INTEGER", .option = "metrics_port",
           .default_value = number(kDefaults.metrics_port),
           .description = "Configured metrics HTTP port (0: no endpoint; requires enable_metrics).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.metrics_port); })});
  startup({.name = "metrics_bind_address", .input_type = "VARCHAR", .option = "metrics_bind_address",
           .default_value = kDefaults.metrics_bind_address,
           .description = "Configured metrics listener address; requires enable_metrics.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return r.config.metrics_bind_address; })});
  startup({.name = "block_sensitive_paths", .input_type = "BOOLEAN", .option = "block_sensitive_paths",
           .default_value = Bool(kDefaults.block_sensitive_paths),
           .description = "Protect credential and system files from SQL file access.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.block_sensitive_paths); })});
  startup({.name = "block_unredacted_secrets", .input_type = "BOOLEAN", .option = "block_unredacted_secrets",
           .default_value = Bool(kDefaults.block_unredacted_secrets),
           .description = "Refuse attempts to enable unredacted secret output.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return Bool(r.config.block_unredacted_secrets); })});
  startup({.name = "login_lockout_threshold", .input_type = "INTEGER", .option = "login_lockout_threshold",
           .default_value = number(kDefaults.login_lockout_threshold),
           .description = "Failed password sign-ins of one user from one client address that lock the pair (0: never).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_lockout_threshold); })});
  startup({.name = "login_lockout_seconds", .input_type = "INTEGER", .option = "login_lockout_seconds",
           .default_value = number(kDefaults.login_lockout_seconds),
           .description = "How long a (user, client address) lock lasts, in seconds.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_lockout_seconds); })});
  startup({.name = "login_failure_window_seconds", .input_type = "INTEGER", .option = "login_failure_window_seconds",
           .default_value = number(kDefaults.login_failure_window_seconds),
           .description = "A failure count is forgotten this many seconds after its last failure.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_failure_window_seconds); })});
  startup({.name = "login_user_backoff_after", .input_type = "INTEGER", .option = "login_user_backoff_after",
           .default_value = number(kDefaults.login_user_backoff_after),
           .description = "Failed sign-ins of one user (any address) before its attempts are delayed (0: never).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_user_backoff_after); })});
  startup({.name = "login_address_backoff_after", .input_type = "INTEGER", .option = "login_address_backoff_after",
           .default_value = number(kDefaults.login_address_backoff_after),
           .description = "Failed sign-ins from one client address (any users) before its attempts are delayed (0: never).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_address_backoff_after); })});
  startup({.name = "login_backoff_base_seconds", .input_type = "INTEGER", .option = "login_backoff_base_seconds",
           .default_value = number(kDefaults.login_backoff_base_seconds),
           .description = "The first sign-in delay; each further failure doubles it.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_backoff_base_seconds); })});
  startup({.name = "login_backoff_max_seconds", .input_type = "INTEGER", .option = "login_backoff_max_seconds",
           .default_value = number(kDefaults.login_backoff_max_seconds),
           .description = "The longest sign-in delay (0: no delays).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_backoff_max_seconds); })});
  startup({.name = "login_known_address_days", .input_type = "INTEGER", .option = "login_known_address_days",
           .default_value = number(kDefaults.login_known_address_days),
           .description = "A client address a user signed in from within this many days skips the delays (0: none).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.login_known_address_days); })});
  startup({.name = "password_min_length", .input_type = "INTEGER", .option = "password_min_length",
           .default_value = number(kDefaults.password_min_length),
           .description = "Characters a password set by CREATE USER or ALTER USER needs.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.password_min_length); })});
  startup({.name = "password_min_character_classes", .input_type = "INTEGER", .option = "password_min_character_classes",
           .default_value = number(kDefaults.password_min_character_classes),
           .description = "Kinds of characters (lowercase, uppercase, digits, others) a new password needs.",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.password_min_character_classes); })});
  startup({.name = "password_max_age_days", .input_type = "INTEGER", .option = "password_max_age_days",
           .default_value = number(kDefaults.password_max_age_days),
           .description = "Days after which a store user's password must be changed at its next sign-in (0: never).",
           .admin_only = true,
           .get_global = config_value([](const Runtime& r) { return std::to_string(r.config.password_max_age_days); })});
  startup({.name = "password_temporary_max_age_hours", .input_type = "INTEGER",
           .option = "password_temporary_max_age_hours",
           .default_value = number(kDefaults.password_temporary_max_age_hours),
           .description = "Hours after which a temporary password stops signing in (0: no limit).",
           .admin_only = true,
           .get_global = config_value(
               [](const Runtime& r) { return std::to_string(r.config.password_temporary_max_age_hours); })});
  return s;
}

}  // namespace

const std::vector<Setting>& Settings() {
  static const std::vector<Setting> settings = Build();
  return settings;
}

void CheckReadOnlySetting(const Session& session, const SettingCommand& command) {
  if (!session.read_only_session()) return;
  const bool local = command.scope != SettingCommand::Scope::kGlobal;
  const bool allowed = command.name == "query_timeout" || command.name == "distribution_admission_timeout" ||
                       command.name == "idle_in_transaction_session_timeout" || command.name == "session_tag" ||
                       command.name == "query_tag";
  if (!local || !allowed) {
    throw Error(ErrorCode::kReadOnly,
                "This Hardcharger setting is not allowed in a read-only session", "25006");
  }
}

void ApplySetting(Session& session, const SettingCommand& command) {
  CheckReadOnlySetting(session, command);
  const auto& all = Settings();
  const auto it = std::find_if(all.begin(), all.end(), [&](const Setting& s) { return s.name == command.name; });
  if (it == all.end()) {
    throw Error(ErrorCode::kSqlError, "Unknown Hardcharger setting: hardcharger." + command.name, "42704");
  }
  const Setting& setting = *it;
  if (setting.scope == SettingScope::kStartup) {
    const std::string how = setting.option.empty() ? "" : FlagOf(setting.option);
    throw Error(ErrorCode::kSqlError, "hardcharger." + setting.name + " is fixed at server startup" +
                                          (how.empty() ? "" : " (" + how + ")") + " and cannot be changed with SET",
                "55P02");
  }
  Runtime& runtime = session.runtime();
  using Scope = SettingCommand::Scope;
  const bool to_global = command.scope == Scope::kGlobal ||
                         (command.scope == Scope::kAutomatic && setting.scope == SettingScope::kGlobal);
  if (to_global && setting.scope == SettingScope::kSession) {
    throw Error(ErrorCode::kSqlError, "hardcharger." + setting.name + " can only be set at SESSION scope");
  }
  if (!to_global && setting.scope == SettingScope::kGlobal) {
    throw Error(ErrorCode::kSqlError, "hardcharger." + setting.name + " can only be set with SET GLOBAL");
  }
  const std::optional<std::string> value = command.reset ? std::nullopt : std::optional(command.value);
  if (to_global) {
    if (!session.admin()) {
      throw Error(ErrorCode::kPermissionDenied, "Only admin users can SET GLOBAL hardcharger." + setting.name, "42501");
    }
    // A global setting applies to every session, other tenants' too: not for an
    // administrator token limited to some catalogs.
    if (!session.full_admin()) {
      throw Error(ErrorCode::kPermissionDenied,
                  "SET GLOBAL hardcharger." + setting.name + " needs an administrator without catalog_access rules",
                  "42501");
    }
    setting.set_global(runtime, value);
  } else {
    setting.set_session(session, value);
  }
  Log(LogLevel::kInfo, command.reset ? "setting reset" : "setting changed",
      {{"setting", "hardcharger." + setting.name},
       {"scope", to_global ? "global" : "session"},
       {"value", value.value_or("")},
       {"user", session.principal().name},
       {"session_id", session.id()}});
}

std::shared_ptr<arrow::RecordBatch> SettingsTable(const Session& session) {
  arrow::StringBuilder name, value, session_value, global_value, scope, cli_flag, input_type, default_value, env_var,
      description;
  arrow::BooleanBuilder settable;
  auto opt = [](arrow::StringBuilder& b, const std::optional<std::string>& v) {
    (void)(v ? b.Append(*v) : b.AppendNull());
  };
  for (const Setting& s : Settings()) {
    if (s.admin_only && !session.admin()) continue;
    const auto sess = s.get_session ? s.get_session(session) : std::nullopt;
    const auto glob = s.get_global ? s.get_global(session.runtime()) : std::nullopt;
    (void)name.Append("hardcharger." + s.name);
    (void)value.Append(sess.value_or(glob.value_or(s.default_value)));
    opt(session_value, sess);
    opt(global_value, glob);
    (void)scope.Append(ScopeName(s.scope));
    (void)settable.Append(s.scope != SettingScope::kStartup);
    std::optional<std::string> flag;
    std::optional<std::string> env;
    if (!s.option.empty()) {
      flag = FlagOf(s.option);
      env = "HARDCHARGER_" + Upper(s.option);
    }
    opt(cli_flag, flag);
    (void)input_type.Append(s.input_type);
    (void)default_value.Append(s.default_value);
    opt(env_var, env);
    (void)description.Append(s.description);
  }
  // These are the settings supplied at startup, after DuckDB has normalized
  // them. A subsequent SET affects current_setting(), not this record.
  if (session.full_admin()) {
    for (const auto& [setting, effective] : session.runtime().duckdb_startup) {
      (void)name.Append("hardcharger.duckdb." + setting);
      (void)value.Append(effective);
      (void)session_value.AppendNull();
      (void)global_value.Append(effective);
      (void)scope.Append("STARTUP");
      (void)settable.Append(false);
      (void)cli_flag.Append("--duckdb");
      (void)input_type.Append("VARCHAR");
      (void)default_value.AppendNull();
      (void)env_var.Append("HARDCHARGER_DUCKDB_" + Upper(setting));
      (void)description.Append("DuckDB " + setting + " at server startup.");
    }
  }
  std::vector<std::shared_ptr<arrow::Array>> columns(11);
  (void)name.Finish(&columns[0]);
  (void)value.Finish(&columns[1]);
  (void)session_value.Finish(&columns[2]);
  (void)global_value.Finish(&columns[3]);
  (void)scope.Finish(&columns[4]);
  (void)settable.Finish(&columns[5]);
  (void)cli_flag.Finish(&columns[6]);
  (void)input_type.Finish(&columns[7]);
  (void)default_value.Finish(&columns[8]);
  (void)env_var.Finish(&columns[9]);
  (void)description.Finish(&columns[10]);
  auto schema = arrow::schema({arrow::field("name", arrow::utf8()), arrow::field("value", arrow::utf8()),
                               arrow::field("session_value", arrow::utf8()), arrow::field("global_value", arrow::utf8()),
                               arrow::field("scope", arrow::utf8()), arrow::field("settable", arrow::boolean()),
                               arrow::field("cli_flag", arrow::utf8()), arrow::field("input_type", arrow::utf8()),
                               arrow::field("default_value", arrow::utf8()), arrow::field("env_var", arrow::utf8()),
                               arrow::field("description", arrow::utf8())});
  return arrow::RecordBatch::Make(schema, columns[0]->length(), columns);
}

}  // namespace hardcharger
