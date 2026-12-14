#include "cluster_objects.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <array>
#include <cctype>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace hardcharger {

namespace {

std::string Lower(std::string text) {
  for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

bool IsName(const Token& token) {
  return token.Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || token.Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD);
}

// The parts of a (possibly qualified) name at tokens[i..]: a.b.c -> {a, b, c}; `last`, when
// given, gets the index of the name's last token.
std::vector<std::string> NameParts(const std::vector<Token>& tokens, std::size_t i, std::size_t* last = nullptr) {
  std::vector<std::string> parts;
  while (i < tokens.size() && IsName(tokens[i])) {
    parts.push_back(tokens[i].Value());
    if (last != nullptr) *last = i;
    if (i + 1 < tokens.size() && tokens[i + 1].text == ".") {  // the dot is its own token, not an operator
      i += 2;
      continue;
    }
    break;
  }
  return parts;
}

// Where `token` starts in `piece.text` (tokens are views into it).
std::size_t OffsetOf(const Piece& piece, const Token& token) {
  return static_cast<std::size_t>(token.text.data() - piece.text.data());
}

std::string Join(const std::vector<std::string>& parts) {
  std::string out;
  for (const auto& part : parts) out += (out.empty() ? "" : ".") + part;
  return out;
}

// An object with its kind, name and statement (the rest as for a statement that is not a
// view, macro or type).
ClusterObject MakeObject(std::string kind, std::string name, std::string sql) {
  ClusterObject object;
  object.kind = std::move(kind);
  object.name = std::move(name);
  object.sql = std::move(sql);
  return object;
}

// Whether `catalog` is one every node has its own copy of (so an object made in it must
// be made on every node): a DuckDB catalog, in memory or a file. A lake or a remote
// database holds its objects for every node already.
bool IsLocalCatalog(const std::string& catalog, const ClusterObjectContext& context) {
  const std::string type = Lower(context.catalog_type ? context.catalog_type(catalog) : "");
  return type == "duckdb";
}

// A view, macro or type named at tokens[i..] of `piece`, when it is in a local catalog.
std::optional<ClusterObject> ObjectIn(const std::string& kind, bool creates, std::size_t i, const Piece& piece,
                                      const ClusterObjectContext& context) {
  const auto& t = piece.tokens;
  std::size_t last = i;
  const std::vector<std::string> parts = NameParts(t, i, &last);
  if (parts.empty()) return std::nullopt;
  // Where DuckDB's binder puts the name: a.b.c in catalog a; a.b in catalog a when a catalog of
  // that name is attached (DuckDB refuses a.b as ambiguous when the current catalog also has a
  // schema a, so such a statement never gets here), else in schema a of the current catalog.
  const bool catalog_named = parts.size() == 3 ||
                             (parts.size() == 2 && context.catalog_type && !context.catalog_type(parts[0]).empty());
  const std::string catalog = catalog_named ? parts[0] : (context.current_catalog ? context.current_catalog() : "");
  if (catalog.empty() || !IsLocalCatalog(catalog, context)) return std::nullopt;
  ClusterObject object = MakeObject(kind, Join(parts), std::string(piece.text));
  object.parts = parts;
  object.creates = creates;
  object.name_begin = OffsetOf(piece, t[i]);
  object.name_end = OffsetOf(piece, t[last]) + t[last].text.size();
  // CREATE TYPE name AS ENUM ( <not a label list> ... ): a query, to the statement's end.
  if (creates && kind == "type" && last + 3 < t.size() && t[last + 1].IsWord("AS") && t[last + 2].IsWord("ENUM") &&
      t[last + 3].IsOp("(")) {
    const std::size_t open = last + 3;
    const bool labels = open + 1 < t.size() && (t[open + 1].Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL) || t[open + 1].IsOp(")"));
    if (!labels) {
      object.enum_query_begin = OffsetOf(piece, t[open]);
      object.enum_query_end = object.sql.size();  // the piece ends at its last token
    }
  }
  return object;
}

std::array<unsigned char, 32> DeriveKey(std::string_view secret_key) {
  const std::string material = "hardcharger cluster objects v1\n" + std::string(secret_key);
  std::array<unsigned char, 32> key{};
  SHA256(reinterpret_cast<const unsigned char*>(material.data()), material.size(), key.data());
  return key;
}

const char* kBase64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64(const std::vector<unsigned char>& bytes) {
  std::string out;
  std::size_t i = 0;
  for (; i + 2 < bytes.size(); i += 3) {
    const unsigned v = (bytes[i] << 16) | (bytes[i + 1] << 8) | bytes[i + 2];
    out += kBase64[(v >> 18) & 63]; out += kBase64[(v >> 12) & 63]; out += kBase64[(v >> 6) & 63]; out += kBase64[v & 63];
  }
  if (i + 1 == bytes.size()) {
    const unsigned v = bytes[i] << 16;
    out += kBase64[(v >> 18) & 63]; out += kBase64[(v >> 12) & 63]; out += "==";
  } else if (i + 2 == bytes.size()) {
    const unsigned v = (bytes[i] << 16) | (bytes[i + 1] << 8);
    out += kBase64[(v >> 18) & 63]; out += kBase64[(v >> 12) & 63]; out += kBase64[(v >> 6) & 63]; out += '=';
  }
  return out;
}

std::vector<unsigned char> Unbase64(std::string_view text) {
  std::vector<unsigned char> out;
  unsigned value = 0;
  int bits = 0;
  for (const char c : text) {
    if (c == '=') break;
    const char* at = std::strchr(kBase64, c);
    if (at == nullptr || c == '\0') throw std::runtime_error("not base64");
    value = (value << 6) | static_cast<unsigned>(at - kBase64);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<unsigned char>((value >> bits) & 0xFF));
    }
  }
  return out;
}

}  // namespace

std::optional<ClusterObject> ClassifyClusterObject(DUCKDB_V2_STATEMENT_TYPE type, const Piece& piece,
                                                   const ClusterObjectContext& context) {
  const auto& t = piece.tokens;
  if (t.empty()) return std::nullopt;
  auto word = [&](std::size_t i, std::string_view w) { return i < t.size() && t[i].IsWord(w); };
  switch (type) {
    case DUCKDB_V2_STATEMENT_TYPE_CREATE:
    case DUCKDB_V2_STATEMENT_TYPE_CREATE_FUNC: {
      if (!word(0, "CREATE")) return std::nullopt;
      std::size_t i = 1;
      if (word(i, "OR") && word(i + 1, "REPLACE")) i += 2;
      if (word(i, "TEMP") || word(i, "TEMPORARY")) return std::nullopt;  // a session's own
      if (word(i, "PERSISTENT") && word(i + 1, "SECRET")) {
        i += 2;
        if (word(i, "IF") && word(i + 1, "NOT") && word(i + 2, "EXISTS")) i += 3;
        // CREATE PERSISTENT SECRET [name] (...): an unnamed secret gets DuckDB's default name.
        const std::string name = i < t.size() && IsName(t[i]) ? t[i].Value() : "__default";
        return MakeObject("secret", name, std::string(piece.text));
      }
      if (word(i, "SECRET")) return std::nullopt;  // temporary: shipped with a fragment, not replicated
      std::string kind;
      if (word(i, "MACRO") || word(i, "FUNCTION")) kind = "macro";
      else if (word(i, "VIEW")) kind = "view";
      else if (word(i, "TYPE")) kind = "type";
      else return std::nullopt;
      i += 1;
      if (word(i, "IF") && word(i + 1, "NOT") && word(i + 2, "EXISTS")) i += 3;
      return ObjectIn(kind, true, i, piece, context);
    }
    case DUCKDB_V2_STATEMENT_TYPE_DROP: {
      if (!word(0, "DROP")) return std::nullopt;
      std::size_t i = 1;
      if (word(i, "PERSISTENT") && word(i + 1, "SECRET")) {
        i += 2;
        if (word(i, "IF") && word(i + 1, "EXISTS")) i += 2;
        const std::string name = i < t.size() && IsName(t[i]) ? t[i].Value() : "__default";
        return MakeObject("secret", name, std::string(piece.text));
      }
      if (word(i, "TEMP") || word(i, "TEMPORARY") || word(i, "SECRET")) return std::nullopt;
      std::string kind;
      if (word(i, "MACRO") || word(i, "FUNCTION")) kind = "macro";
      else if (word(i, "VIEW")) kind = "view";
      else if (word(i, "TYPE")) kind = "type";
      else return std::nullopt;
      i += 1;
      if (word(i, "TABLE")) i += 1;  // DROP MACRO TABLE name
      if (word(i, "IF") && word(i + 1, "EXISTS")) i += 2;
      return ObjectIn(kind, false, i, piece, context);
    }
    case DUCKDB_V2_STATEMENT_TYPE_ATTACH: {
      // ATTACH [DATABASE] [IF NOT EXISTS] 'path' [AS alias] [(options)]
      std::size_t i = 1;
      if (word(i, "DATABASE")) i += 1;
      if (word(i, "IF") && word(i + 1, "NOT") && word(i + 2, "EXISTS")) i += 3;
      std::string path, alias;
      if (i < t.size() && t[i].Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL)) path = t[i].Value();
      for (std::size_t j = i; j + 1 < t.size(); ++j) {
        if (t[j].IsWord("AS") && IsName(t[j + 1])) {
          alias = t[j + 1].Value();
          break;
        }
      }
      if (alias.empty()) {
        // DuckDB names it after the path's stem.
        auto slash = path.find_last_of("/\\");
        std::string stem = slash == std::string::npos ? path : path.substr(slash + 1);
        if (auto dot = stem.rfind('.'); dot != std::string::npos && dot > 0) stem.resize(dot);
        alias = stem == ":memory:" ? "memory" : stem;
      }
      if (alias.empty()) return std::nullopt;
      return MakeObject("catalog", alias, std::string(piece.text));
    }
    case DUCKDB_V2_STATEMENT_TYPE_DETACH: {
      std::size_t i = 1;
      if (word(i, "DATABASE")) i += 1;
      if (word(i, "IF") && word(i + 1, "EXISTS")) i += 2;
      if (i >= t.size() || !IsName(t[i])) return std::nullopt;
      return MakeObject("catalog", t[i].Value(), std::string(piece.text));
    }
    case DUCKDB_V2_STATEMENT_TYPE_LOAD:
    case DUCKDB_V2_STATEMENT_TYPE_EXTENSION: {
      // INSTALL name [FROM repo]; LOAD name; FORCE INSTALL name.
      std::size_t i = 0;
      if (word(i, "FORCE")) i += 1;
      if (!word(i, "INSTALL") && !word(i, "LOAD")) return std::nullopt;
      i += 1;
      if (i >= t.size()) return std::nullopt;
      return MakeObject("extension", t[i].Value(), std::string(piece.text));
    }
    // Runtime settings propagate only through explicit ON CLUSTER, not the persistent
    // object log. Existing historical setting records remain replayable for compatibility.
    default:
      return std::nullopt;
  }
}

std::string QualifiedClusterSql(const ClusterObject& object, const std::string& catalog, const std::string& schema,
                                const std::string& name, const std::optional<std::vector<std::string>>& enum_labels) {
  if (object.name_begin == std::string::npos || object.name_end > object.sql.size()) return object.sql;
  std::string out = object.sql.substr(0, object.name_begin);
  out += SqlIdentifier(catalog) + "." + SqlIdentifier(schema) + "." + SqlIdentifier(name);
  if (enum_labels && object.enum_query_begin != std::string::npos && object.enum_query_begin >= object.name_end &&
      object.enum_query_end <= object.sql.size()) {
    out += object.sql.substr(object.name_end, object.enum_query_begin - object.name_end);
    std::string list;
    for (const auto& label : *enum_labels) list += (list.empty() ? "" : ", ") + SqlLiteral(label);
    out += "(" + list + ")";
    out += object.sql.substr(object.enum_query_end);
  } else {
    out += object.sql.substr(object.name_end);
  }
  return out;
}

std::string EncryptClusterPayload(std::string_view secret_key, std::string_view plaintext) {
  const auto key = DeriveKey(secret_key);
  std::vector<unsigned char> nonce(12);
  if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) throw std::runtime_error("no random nonce");
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  std::vector<unsigned char> out(plaintext.size() + 16);
  int length = 0, total = 0;
  if (!ctx || EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(), nonce.data()) != 1 ||
      EVP_EncryptUpdate(ctx.get(), out.data(), &length, reinterpret_cast<const unsigned char*>(plaintext.data()),
                        static_cast<int>(plaintext.size())) != 1) {
    throw std::runtime_error("encryption failed");
  }
  total = length;
  if (EVP_EncryptFinal_ex(ctx.get(), out.data() + total, &length) != 1) throw std::runtime_error("encryption failed");
  total += length;
  std::vector<unsigned char> tag(16);
  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, 16, tag.data()) != 1) throw std::runtime_error("encryption failed");
  std::vector<unsigned char> bytes = nonce;
  bytes.insert(bytes.end(), out.begin(), out.begin() + total);
  bytes.insert(bytes.end(), tag.begin(), tag.end());
  return "v1:" + Base64(bytes);
}

std::string DecryptClusterPayload(std::string_view secret_key, std::string_view payload) {
  if (!payload.starts_with("v1:")) throw std::runtime_error("not a cluster payload this server can read");
  const std::vector<unsigned char> bytes = Unbase64(payload.substr(3));
  if (bytes.size() < 12 + 16) throw std::runtime_error("damaged cluster payload");
  const auto key = DeriveKey(secret_key);
  const unsigned char* nonce = bytes.data();
  const unsigned char* ciphertext = bytes.data() + 12;
  const int ciphertext_length = static_cast<int>(bytes.size() - 12 - 16);
  std::vector<unsigned char> tag(bytes.end() - 16, bytes.end());
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  std::vector<unsigned char> out(static_cast<std::size_t>(ciphertext_length) + 16);
  int length = 0, total = 0;
  if (!ctx || EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(), nonce) != 1 ||
      EVP_DecryptUpdate(ctx.get(), out.data(), &length, ciphertext, ciphertext_length) != 1) {
    throw std::runtime_error("decryption failed");
  }
  total = length;
  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, 16, tag.data()) != 1 ||
      EVP_DecryptFinal_ex(ctx.get(), out.data() + total, &length) != 1) {
    throw std::runtime_error("the cluster payload was made with another secret key, or is damaged");
  }
  total += length;
  return std::string(reinterpret_cast<const char*>(out.data()), static_cast<std::size_t>(total));
}

}  // namespace hardcharger
