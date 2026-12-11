#include "sql_text.hpp"

#include <algorithm>
#include <ctime>
#include <cctype>
#include <format>

#include "duckdb_v2.hpp"
#include "platform.hpp"

namespace hardcharger {

namespace {

using TokenIterator = chargewire_duckdb::Owned<duckdb_v2_token_iterator_handle, duckdb_v2_token_iterator_destroy>;

std::string Lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return std::tolower(c); });
  return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
         });
}

}  // namespace

bool Token::IsWord(std::string_view word) const {
  return (type == DUCKDB_V2_TOKEN_TYPE_KEYWORD || type == DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) &&
         !text.starts_with('"') && EqualsIgnoreCase(text, word);
}

bool Token::IsOp(std::string_view op) const {
  return type == DUCKDB_V2_TOKEN_TYPE_OPERATOR && text.starts_with(op);
}

std::string Token::Value() const {
  if (type == DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL) return Unquote(text);
  if (type == DUCKDB_V2_TOKEN_TYPE_IDENTIFIER && text.starts_with('"')) return Lower(Unquote(text));
  return Lower(text);
}

std::optional<std::string> ParseExplainDistributed(const Piece& piece) {
  const auto& t = piece.tokens;
  if (t.size() < 3 || !t[0].IsWord("EXPLAIN") || !t[1].IsWord("DISTRIBUTED")) return std::nullopt;
  // The statement is the text from the third token on.
  const auto offset = static_cast<std::size_t>(t[2].text.data() - piece.text.data());
  if (offset >= piece.text.size()) return std::nullopt;
  return std::string(piece.text.substr(offset));
}

std::string Unquote(std::string_view literal) {
  if (literal.size() >= 2 && literal.front() == '$') {
    const auto tag_end = literal.find('$', 1);
    if (tag_end != std::string_view::npos) {
      const std::string_view tag = literal.substr(0, tag_end + 1);
      if (literal.size() >= 2 * tag.size() && literal.ends_with(tag)) {
        return std::string(literal.substr(tag.size(), literal.size() - 2 * tag.size()));
      }
    }
    return std::string(literal);
  }
  bool escapes = false;
  if (literal.size() >= 3 && (literal.front() == 'E' || literal.front() == 'e') && literal[1] == '\'') {
    escapes = true;
    literal.remove_prefix(1);
  }
  if (literal.size() < 2) return std::string(literal);
  const char quote = literal.front();
  if ((quote != '\'' && quote != '"') || literal.back() != quote) return std::string(literal);
  std::string out;
  for (std::size_t i = 1; i + 1 < literal.size(); i++) {
    const char c = literal[i];
    if (escapes && c == '\\' && i + 2 < literal.size()) {
      out += literal[++i];
    } else if (c == quote && i + 2 < literal.size() && literal[i + 1] == quote) {
      out += quote;
      i++;
    } else {
      out += c;
    }
  }
  return out;
}

std::vector<Token> Tokenize(duckdb_v2_connection_handle connection, std::string_view sql) {
  const duckdb_v2_str text{sql.data(), sql.size()};
  TokenIterator iterator;
  chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_tokenize_sql(connection, &text, iterator.out(), err); });
  std::vector<Token> tokens;
  for (;;) {
    DUCKDB_V2_TOKEN_TYPE type = DUCKDB_V2_TOKEN_TYPE_INVALID;
    idx_t start = 0;
    idx_t length = 0;
    chargewire_duckdb::Call([&](auto* err) {
      return duckdb_v2_token_iterator_next(iterator.get(), &type, &start, &length, err);
    });
    if (type == DUCKDB_V2_TOKEN_TYPE_END_OF_INPUT) return tokens;
    tokens.push_back({type, sql.substr(start, length)});
  }
}

std::vector<Piece> SplitStatements(duckdb_v2_connection_handle connection, std::string_view sql) {
  std::vector<Piece> pieces;
  Piece current;
  auto flush = [&] {
    if (!current.tokens.empty()) {
      const char* begin = current.tokens.front().text.data();
      const auto& last = current.tokens.back().text;
      current.text = std::string_view(begin, static_cast<std::size_t>(last.data() + last.size() - begin));
      pieces.push_back(std::move(current));
    }
    current = Piece{};
  };
  for (const Token& token : Tokenize(connection, sql)) {
    if (token.Is(DUCKDB_V2_TOKEN_TYPE_TERMINATOR)) {
      flush();
    } else if (!token.Is(DUCKDB_V2_TOKEN_TYPE_COMMENT)) {
      current.tokens.push_back(token);
    }
  }
  flush();
  return pieces;
}

std::optional<ClusterSettingCommand> ParseClusterSettingCommand(const Piece& piece) {
  const auto& tokens = piece.tokens;
  if (tokens.size() < 3 || (!tokens[0].IsWord("SET") && !tokens[0].IsWord("RESET")) ||
      !tokens[tokens.size() - 2].IsWord("ON") || !tokens.back().IsWord("CLUSTER")) return std::nullopt;
  ClusterSettingCommand command;
  const std::size_t end = tokens.size() - 2;
  if (end < 3 || !tokens[1].IsWord("GLOBAL")) {
    command.error = "ON CLUSTER requires SET GLOBAL <setting> = <value> or RESET GLOBAL <setting>";
    return command;
  }
  std::size_t i = 2;
  auto identifier = [](const Token& t) {
    return t.Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t.Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD);
  };
  if (!identifier(tokens[i])) {
    command.error = "ON CLUSTER requires a setting name";
    return command;
  }
  ++i;
  while (i + 1 < end && tokens[i].text == "." && identifier(tokens[i + 1])) i += 2;
  if ((tokens[0].IsWord("RESET") && i != end) ||
      (tokens[0].IsWord("SET") && (i + 1 >= end || (tokens[i].text != "=" && !tokens[i].IsWord("TO"))))) {
    command.error = "invalid SET/RESET GLOBAL command before ON CLUSTER";
    return command;
  }
  command.sql = std::string(piece.text.substr(0, tokens[end].text.data() - piece.text.data()));
  return command;
}

std::optional<SettingCommand> ParseSettingCommand(const Piece& piece) {
  const auto& t = piece.tokens;
  std::size_t i = 0;
  SettingCommand command;
  if (i < t.size() && t[i].IsWord("RESET")) {
    command.reset = true;
  } else if (!(i < t.size() && t[i].IsWord("SET"))) {
    return std::nullopt;
  }
  i++;
  if (i < t.size() && (t[i].IsWord("SESSION") || t[i].IsWord("LOCAL"))) {
    command.scope = SettingCommand::Scope::kSession;
    i++;
  } else if (i < t.size() && t[i].IsWord("GLOBAL")) {
    command.scope = SettingCommand::Scope::kGlobal;
    i++;
  }
  // prefix '.' name. (DuckDB's tokenizer reports a lone '.' as a number literal, so it
  // is matched by its text.)
  if (i >= t.size()) return std::nullopt;
  std::string name = t[i].Value();
  i++;
  while (i + 1 < t.size() && t[i].text == ".") {
    name += "." + t[i + 1].Value();
    i += 2;
  }
  const std::string prefix = "hardcharger.";
  if (!name.starts_with(prefix) || name.size() == prefix.size()) return std::nullopt;
  command.name = name.substr(prefix.size());
  if (command.reset) {
    if (i != t.size()) return std::nullopt;
    return command;
  }
  if (i < t.size() && (t[i].IsOp("=") || t[i].IsWord("TO"))) {
    i++;
  } else {
    return std::nullopt;
  }
  if (i >= t.size()) {
    command.value.clear();
    return command;
  }
  if (i + 1 == t.size() && t[i].Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL)) {
    command.value = Unquote(t[i].text);
  } else {
    const char* begin = t[i].text.data();
    const auto& last = t.back().text;
    command.value = std::string(begin, static_cast<std::size_t>(last.data() + last.size() - begin));
  }
  return command;
}

std::optional<std::string> ParseKillSession(const Piece& piece) {
  if (piece.tokens.size() < 2 || !piece.tokens[0].IsWord("KILL") || !piece.tokens[1].IsWord("SESSION")) {
    return std::nullopt;
  }
  // After the two words: white space, then the id as one literal, one quoted name or a bare
  // id, and nothing more. Read by hand: the statement can be of any length, and a regular
  // expression's matcher may recurse once per character of it (libstdc++'s does).
  auto is_space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  const std::string_view text = piece.text;
  const std::string_view kill = piece.tokens[0].text;
  const std::string_view session = piece.tokens[1].text;
  const std::string_view between(kill.data() + kill.size(), static_cast<std::size_t>(session.data() - (kill.data() + kill.size())));
  if (kill.data() != text.data() || between.empty() || !std::all_of(between.begin(), between.end(), is_space)) {
    return std::string();  // (a comment between the words: not the command)
  }
  std::size_t at = static_cast<std::size_t>(session.data() + session.size() - text.data());
  const std::size_t after_words = at;
  while (at < text.size() && is_space(text[at])) at++;
  std::size_t end = text.size();
  while (end > at && is_space(text[end - 1])) end--;
  const std::string_view id = text.substr(at, end - at);
  if (at == after_words || id.empty()) return std::string();  // a KILL SESSION without a usable id
  if (id.size() >= 2 && (id.front() == '\'' || id.front() == '"') && id.back() == id.front()) {
    const std::string_view inner = id.substr(1, id.size() - 2);
    return inner.find(id.front()) == std::string_view::npos ? std::string(inner) : std::string();
  }
  const bool bare = std::all_of(id.begin(), id.end(), [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
  });
  return bare ? std::string(id) : std::string();
}

namespace {

std::string Doubled(std::string_view text, char quote) {
  std::string out(1, quote);
  for (char c : text) {
    out += c;
    if (c == quote) out += quote;
  }
  out += quote;
  return out;
}

}  // namespace

std::string SqlLiteral(std::string_view text) { return Doubled(text, '\''); }

std::string SqlIdentifier(std::string_view name) { return Doubled(name, '"'); }

std::string SqlTimestamp(std::chrono::system_clock::time_point time) {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
  const std::time_t seconds = static_cast<std::time_t>(us / 1000000);
  const std::tm utc = UtcTime(seconds);
  char buffer[32];
  const std::size_t length = std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &utc);
  return std::format("'{}.{:06}+00'::TIMESTAMPTZ", std::string_view(buffer, length), us % 1000000);
}

}  // namespace hardcharger
