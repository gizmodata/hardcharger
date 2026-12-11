#include "internal_sql.hpp"

#include <algorithm>
#include <map>
#include <vector>
#include "logging.hpp"
#include "redact.hpp"
#include "sql_text.hpp"

namespace hardcharger {
InternalStatement BindInternalSql(duckdb_v2_connection_handle connection, std::string_view sql) {
  InternalStatement result{std::string(sql)};
  const auto pieces = SplitStatements(connection, sql);
  if (pieces.size() != 1) return result;
  const auto& t = pieces[0].tokens;
  // Existing binds belong to the caller. Never collide with or partially rebind them.
  for (const auto& token : t) {
    if (!token.Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL) &&
        (token.text.starts_with('$') || token.text.starts_with('?'))) return result;
  }
  std::map<std::size_t, std::string> selected;
  auto string = [&](std::size_t at) { return at < t.size() && t[at].Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL) &&
      (t[at].text.starts_with('\'') || t[at].text.starts_with('$')); };
  auto list = [&](std::size_t at, std::string_view close) {
    std::vector<std::size_t> values;
    while (string(at)) {
      values.push_back(at++);
      if (at < t.size() && t[at].text == close) {
        for (auto index : values) selected[index] = "file";
        return;
      }
      if (at >= t.size() || t[at++].text != ",") return;
    }
  };
  for (std::size_t i = 0; i < t.size(); ++i) {
    // The planner's filename IN / NOT IN lists, including qualified/quoted columns.
    if ((t[i].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t[i].Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD)) &&
        t[i].Value() == "filename") {
      auto at = i + 1;
      if (at < t.size() && t[at].IsWord("NOT")) ++at;
      if (at + 1 < t.size() && t[at].IsWord("IN") && t[at + 1].text == "(") list(at + 2, ")");
    }
    if (!t.empty() && t[0].IsWord("COPY") && t[i].IsWord("TO") && string(i + 1)) selected[i + 1] = "file";
    if (i + 1 >= t.size() || t[i + 1].text != "(") continue;
    const auto name = t[i].Value();
    int wanted = -1;
    std::string kind = "file";
    if (name == "read_parquet" || name == "parquet_scan") wanted = 0;
    if (name == "ducklake_add_data_files") wanted = 2;
    if (name == "hardcharger_cluster_fragments") { wanted = 0; kind = "sql"; }
    if (wanted < 0) continue;
    int depth = 0, argument = 0;
    for (auto at = i + 2; at < t.size(); ++at) {
      if (depth == 0 && argument == wanted) {
        if (string(at)) selected[at] = kind;
        else if (kind == "file" && t[at].text == "[") list(at + 1, "]");
        break;
      }
      if (t[at].text == "(" || t[at].text == "[") ++depth;
      if (t[at].text == ")" || t[at].text == "]") { if (depth-- == 0) break; }
      if (depth == 0 && t[at].text == ",") ++argument;
    }
  }
  if (selected.empty()) return result;
  boost::json::object parameters;
  std::map<std::pair<std::string, std::string>, std::string> names;
  std::string out;
  std::size_t copied = 0;
  for (const auto& [at, kind] : selected) {
    const auto value = t[at].Value();
    const auto key = std::make_pair(kind, value);
    auto found = names.find(key);
    std::string name;
    if (found != names.end()) name = found->second;
    else {
      name = "hc_" + kind + "_" + std::to_string(names.size() + 1);
      names[key] = name;
      parameters[name] = value;
    }
    const auto begin = static_cast<std::size_t>(t[at].text.data() - sql.data());
    out += sql.substr(copied, begin - copied);
    out += "$" + name;
    copied = begin + t[at].text.size();
  }
  out += sql.substr(copied);
  result.sql = std::move(out);
  result.parameters = std::move(parameters);
  return result;
}

boost::json::array InternalParameters(const InternalStatement& statement) {
  boost::json::array values;
  if (!statement.parameters.is_object()) return values;
  std::size_t budget = 256000, omitted = 0;
  for (const auto& entry : statement.parameters.as_object()) {
    if (!entry.value().is_string()) continue;
    if (values.size() >= 1000 || budget < 128) { ++omitted; continue; }
    const bool sql = entry.key().starts_with("hc_sql_");
    // Redact before truncating, so even a credential spanning the boundary is masked.
    const auto raw = entry.value().as_string();
    std::string text = sql ? LoggableSql(raw, raw.size()) : RedactCredentials(std::string(raw));
    const auto limit = std::min(budget, sql ? kInternalSqlLimit : std::size_t{4096});
    const bool truncated = text.size() > limit;
    if (truncated) {
      auto end = limit;
      while (end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
      text = text.substr(0, end) + "\xe2\x80\xa6";
    }
    budget -= std::min(budget, text.size());
    values.push_back({{"name", entry.key()}, {"kind", sql ? "sql" : "file"}, {"value", text}, {"truncated", truncated}});
  }
  if (omitted) values.push_back(boost::json::object{{"omitted", omitted}});
  return values;
}
}  // namespace hardcharger
