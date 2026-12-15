#include "http_client.hpp"

#include <openssl/evp.h>
#include <openssl/ssl.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/core/string.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/url/parse.hpp>
#include <cctype>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <stdexcept>
#include <string_view>

#include "exchange_net.hpp"
#include "platform.hpp"

namespace hardcharger {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;

namespace {

constexpr int kMaxRedirects = 5;

bool Readable(const char* path) { return std::ifstream(path).good(); }

struct Target {
  bool tls;
  std::string host;
  std::string port;
  std::string path;  // with its query
};

Target Parse(const std::string& url) {
  auto parsed = boost::urls::parse_uri(url);
  if (!parsed) throw std::runtime_error("not a URL: " + url);
  const auto& u = *parsed;
  const std::string scheme(u.scheme());
  if (scheme != "http" && scheme != "https") throw std::runtime_error("not an http(s) URL: " + url);
  Target target{scheme == "https", std::string(u.encoded_host_address()), std::string(u.port()),
                std::string(u.encoded_resource())};
  if (target.host.size() > 1 && target.host.front() == '[') target.host = target.host.substr(1, target.host.size() - 2);
  if (target.port.empty()) target.port = target.tls ? "443" : "80";
  if (target.path.empty()) target.path = "/";
  return target;
}

// Resolves `location` (absolute, or a path) against the URL it came from.
std::string Resolve(const std::string& from, const std::string& location) {
  if (location.find("://") != std::string::npos) return location;
  const Target base = Parse(from);
  const std::string origin = (base.tls ? "https://" : "http://") + HostHeader(base.host, base.port, base.tls);
  return origin + (location.starts_with("/") ? location : "/" + location);
}

template <class Stream>
asio::awaitable<HttpResponse> Exchange(Stream& stream, http::request<http::string_body>& request, uint64_t max_response_bytes = 0) {
  co_await http::async_write(stream, request, asio::use_awaitable);
  beast::flat_buffer buffer;
  http::response_parser<http::string_body> parser;
  if (max_response_bytes) parser.body_limit(max_response_bytes);
  co_await http::async_read(stream, buffer, parser, asio::use_awaitable);
  auto response = parser.release();
  HttpResponse out{static_cast<int>(response.result_int()), std::move(response.body()), {}, {}};
  if (auto etag = response.find(http::field::etag); etag != response.end()) out.etag = std::string(etag->value());
  if (auto wait = response.find("Hardcharger-Admission-Wait"); wait != response.end())
    out.admission_wait = std::string(wait->value());
  if (out.status >= 300 && out.status < 400) {
    if (auto location = response.find(http::field::location); location != response.end()) {
      out.location = std::string(location->value());
    }
  }
  co_return out;
}

asio::awaitable<HttpResponse> Call(Target target, http::request<http::string_body> request, ssl::context* tls,
                                   uint64_t max_response_bytes = 0) {
  auto executor = co_await asio::this_coro::executor;
  tcp::resolver resolver(executor);
  const auto endpoints = co_await resolver.async_resolve(target.host, target.port, asio::use_awaitable);
  if (tls == nullptr) {
    beast::tcp_stream stream(executor);
    co_await stream.async_connect(endpoints, asio::use_awaitable);
    auto response = co_await Exchange(stream, request, max_response_bytes);
    beast::error_code ignored;
    stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
    co_return response;
  }
  beast::ssl_stream<beast::tcp_stream> stream(executor, *tls);
  // SNI, and the certificate must name the host.
  if (!SSL_set_tlsext_host_name(stream.native_handle(), target.host.c_str())) {
    throw std::runtime_error("cannot set the TLS server name for " + target.host);
  }
  stream.set_verify_callback(ssl::host_name_verification(target.host));
  co_await beast::get_lowest_layer(stream).async_connect(endpoints, asio::use_awaitable);
  co_await stream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
  auto response = co_await Exchange(stream, request, max_response_bytes);
  co_return response;  // no TLS close_notify: some servers never answer it
}

// A header name or value that could end the header early (CR, LF) or the C string (NUL).
bool Injects(std::string_view text) {
  return text.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos;
}

// Headers that carry the caller's credentials: kept to the origin they were meant for.
bool Credential(std::string_view name) {
  return boost::beast::iequals(name, "authorization") || boost::beast::iequals(name, "cookie") ||
         boost::beast::iequals(name, "proxy-authorization");
}

bool SameOrigin(const std::string& a, const std::string& b) {
  const Target x = Parse(a), y = Parse(b);
  return x.tls == y.tls && boost::beast::iequals(x.host, y.host) && x.port == y.port;
}

std::string Seconds(std::chrono::milliseconds timeout) {
  if (timeout.count() % 1000 == 0) return std::to_string(timeout.count() / 1000) + "s";
  return std::to_string(timeout.count()) + "ms";
}

// The TLS context for one HTTPS request: the CA file named (else the system's bundle), and the
// client certificate and key when both are named.
void ConfigureTls(ssl::context& tls, const HttpTlsOptions& options) {
  try {
    if (!options.ca_file.empty()) {
      tls.load_verify_file(options.ca_file);
    } else if (auto bundle = FindSystemCaCertFile()) {
      tls.load_verify_file(*bundle);
    } else {
      AddSystemTrustStore(tls.native_handle());  // OpenSSL's default paths; Windows' store
    }
  } catch (const boost::system::system_error& e) {
    throw std::invalid_argument("cannot load the CA file " + options.ca_file + ": " + e.code().message());
  }
  if (!options.additional_ca_file.empty()) tls.load_verify_file(options.additional_ca_file);
  if (!options.client_cert_file.empty()) {
    try {
      tls.use_certificate_chain_file(options.client_cert_file);
    } catch (const boost::system::system_error& e) {
      throw std::invalid_argument("cannot load the client certificate " + options.client_cert_file + ": " +
                                  e.code().message());
    }
    try {
      tls.use_private_key_file(options.client_key_file, ssl::context::pem);
    } catch (const boost::system::system_error& e) {
      throw std::invalid_argument("cannot load the client key " + options.client_key_file + ": " + e.code().message());
    }
    if (SSL_CTX_check_private_key(tls.native_handle()) != 1) {
      throw std::invalid_argument("the client key " + options.client_key_file + " does not match the certificate " +
                                  options.client_cert_file);
    }
  }
  tls.set_verify_mode(ssl::verify_peer);
}

void CheckOptions(const HttpRequestOptions& options) {
  for (const auto& [name, value] : options.headers) {
    if (name.empty() || Injects(name) || Injects(value)) {
      throw std::invalid_argument("HTTP header " + (Injects(name) ? std::string("name") : name) +
                                  " is empty or holds a line break");
    }
  }
  if (options.tls.client_cert_file.empty() != options.tls.client_key_file.empty()) {
    throw std::invalid_argument("a client certificate and its key are named together, or neither");
  }
  if (options.timeout.count() <= 0) throw std::invalid_argument("HTTP timeout must be positive");
}

// One request, with `timeout` covering all of it (name lookup included). `credentials`: send
// the caller's Authorization/Cookie headers (false after a redirect to another origin).
HttpResponse Once(const std::string& url, http::verb method, const std::string& body, const std::string& content_type,
                  const HttpRequestOptions& options, bool credentials) {
  const Target target = Parse(url);
  http::request<http::string_body> request(method, target.path, 11);
  request.set(http::field::host, HostHeader(target.host, target.port, target.tls));
  request.set(http::field::user_agent, "Hardcharger");
  request.set(http::field::accept, "application/json");
  for (const auto& [name, value] : options.headers) {
    if (!credentials && Credential(name)) continue;
    request.set(name, value);
  }
  if (method == http::verb::post) {
    request.set(http::field::content_type, content_type);
    request.body() = body;
    request.prepare_payload();
  }
  std::optional<ssl::context> tls;
  if (target.tls) {
    tls.emplace(ssl::context::tls_client);
    ConfigureTls(*tls, options.tls);
  }
  asio::io_context io;
  std::optional<HttpResponse> result;
  std::exception_ptr error;
  asio::co_spawn(io, Call(target, std::move(request), tls ? &*tls : nullptr),
                 [&](std::exception_ptr e, HttpResponse response) {
                   error = e;
                   if (!e) result = std::move(response);
                 });
  io.run_for(options.timeout);
  if (error) std::rethrow_exception(error);
  if (!result) throw std::runtime_error("no answer within " + Seconds(options.timeout));
  return *result;
}

HttpResponse Fetch(std::string url, http::verb method, std::string body, std::string content_type,
                   const HttpRequestOptions& options) {
  CheckOptions(options);
  const std::string origin = url;
  for (int hop = 0;; hop++) {
    HttpResponse response;
    try {
      response = Once(url, method, body, content_type, options, SameOrigin(origin, url));
    } catch (const boost::system::system_error& e) {
      throw std::runtime_error("HTTP request to " + url + " failed: " + e.code().message());
    } catch (const std::runtime_error& e) {
      throw std::runtime_error("HTTP request to " + url + " failed: " + e.what());
    }
    const bool redirect = response.status == 301 || response.status == 302 || response.status == 303 ||
                          response.status == 307 || response.status == 308;
    if (!redirect || !options.follow_redirects || hop == kMaxRedirects) return response;
    url = Resolve(url, response.location);
    // 303 (and, as browsers do, 301/302 after a POST) continue as a GET.
    if (response.status != 307 && response.status != 308) {
      method = http::verb::get;
      body.clear();
    }
  }
}

HttpRequestOptions RequestOptions(const HttpOptions& original) {
  HttpRequestOptions options;
  options.timeout = original.timeout;
  options.tls.additional_ca_file = original.ca_file;
  return options;
}

}  // namespace

bool IsHttpBaseUrl(const std::string& url) {
  const auto parsed = boost::urls::parse_uri(url);
  return parsed && (parsed->scheme() == "http" || parsed->scheme() == "https") && !parsed->encoded_host().empty() &&
         (!parsed->has_port() || parsed->port_number() != 0) && !parsed->has_userinfo() && !parsed->has_query() &&
         !parsed->has_fragment();
}

std::optional<std::string> FindSystemCaCertFile() {
  if (const char* env = std::getenv("SSL_CERT_FILE"); env != nullptr && *env != '\0' && Readable(env)) {
    return std::string(env);
  }
#ifndef _WIN32  // Windows has no bundle file: its certificate store is read instead
  static constexpr const char* kBundles[] = {
      "/etc/ssl/certs/ca-certificates.crt",    // Debian, Ubuntu, Alpine
      "/etc/pki/tls/certs/ca-bundle.crt",      // RHEL, CentOS, Fedora, Amazon Linux
      "/etc/ssl/ca-bundle.pem",                // OpenSUSE
      "/etc/pki/tls/cacert.pem",               // OpenELEC
      "/etc/ssl/cert.pem",                     // macOS, Alpine, BSD
      "/usr/local/etc/openssl@3/cert.pem",     // Homebrew (Intel)
      "/opt/homebrew/etc/openssl@3/cert.pem",  // Homebrew (Apple Silicon)
  };
  for (const char* path : kBundles) {
    if (Readable(path)) return std::string(path);
  }
#endif
  return std::nullopt;
}

HttpResponse HttpGet(const std::string& url, const HttpRequestOptions& options) {
  return Fetch(url, http::verb::get, {}, {}, options);
}

HttpResponse HttpPost(const std::string& url, const std::string& body, const std::string& content_type,
                      const HttpRequestOptions& options) {
  if (Injects(content_type)) throw std::invalid_argument("HTTP content type holds a line break");
  return Fetch(url, http::verb::post, body, content_type, options);
}

std::string BasicAuthorization(std::string_view user, std::string_view password) {
  if (user.find(':') != std::string_view::npos) throw std::invalid_argument("a Basic auth user name cannot hold ':'");
  const std::string plain = std::string(user) + ":" + std::string(password);
  std::string encoded(4 * ((plain.size() + 2) / 3), '\0');
  const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()),
                                reinterpret_cast<const unsigned char*>(plain.data()), static_cast<int>(plain.size()));
  encoded.resize(n < 0 ? 0 : static_cast<size_t>(n));
  return "Basic " + encoded;
}

static HttpResponse PeerRequest(const std::string& url, const PeerHttpOptions& options, http::verb method) {
  const Target target = Parse(url);
  if (!target.tls && !(method == http::verb::post && options.allow_plaintext)) {
    throw std::runtime_error("a node's call to " + url + " needs https");
  }
  ssl::context tls(ssl::context::tls_client);
  if (target.tls) {
    SSL_CTX_set_min_proto_version(tls.native_handle(), TLS1_2_VERSION);
    tls.load_verify_file(options.ca_file);  // the cluster CA only
    tls.use_certificate_chain_file(options.cert_file);
    tls.use_private_key_file(options.key_file, ssl::context::pem);
    tls.set_verify_mode(ssl::verify_peer);
    if (!options.crl_file.empty()) {
      X509_STORE* store = SSL_CTX_get_cert_store(tls.native_handle());
      exchange::LoadPeerCrls(store, options.crl_file, options.ca_file);
      X509_STORE_set_flags(store, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
    }
  }
  http::request<http::string_body> request(method, target.path, 11);
  if (method == http::verb::post) request.prepare_payload();
  request.set(http::field::host, HostHeader(target.host, target.port, target.tls));
  request.set(http::field::user_agent, "Hardcharger");
  request.set(http::field::accept, "application/json");

  auto call = [&]() -> asio::awaitable<HttpResponse> {
    if (!target.tls) {
      request.set(http::field::authorization, "Bearer " + options.mint_token(""));
      co_return co_await Call(target, std::move(request), nullptr, options.max_response_bytes);
    }
    auto executor = co_await asio::this_coro::executor;
    tcp::resolver resolver(executor);
    const auto endpoints = co_await resolver.async_resolve(target.host, target.port, asio::use_awaitable);
    beast::ssl_stream<beast::tcp_stream> stream(executor, tls);
    co_await beast::get_lowest_layer(stream).async_connect(endpoints, asio::use_awaitable);
    std::string host = target.host;
    if (host.size() > 1 && host.back() == '.') host.pop_back();
    boost::system::error_code ip_error;
    asio::ip::make_address(host, ip_error);
    if (ip_error && !SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
      throw std::runtime_error("cannot set the TLS server name for " + host);
    }
    stream.set_verify_callback(ssl::host_name_verification(host));
    auto refuse = [&](const std::string& why) {
      if (options.on_certificate_refused) options.on_certificate_refused(why);
      throw std::runtime_error(why);
    };
    try {
      co_await stream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
    } catch (const boost::system::system_error&) {
      const long verified = SSL_get_verify_result(stream.native_handle());
      if (verified != X509_V_OK) refuse(std::string("its certificate does not verify: ") + X509_verify_cert_error_string(verified));
      throw;
    }
    // The chain verified against the cluster CA; it must also name a node of this cluster (the
    // node asked for, when known) before the token is sent.
    std::string cluster, node;
    if (!exchange::PeerCertificateNode(stream.native_handle(), options.names_only, cluster, node)) {
      refuse("its certificate names no node of this cluster");
    }
    auto lower = [](std::string text) {
      for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return text;
    };
    if (!options.names_only && lower(cluster) != lower(options.cluster_id)) {
      refuse("its certificate is for cluster " + cluster + ", not this one");
    }
    if (!options.node_name.empty() && node != options.node_name) {
      refuse("its certificate is for node " + node + ", not " + options.node_name);
    }
    // Bind to the certificate presented on this connection, including after an on-disk renewal.
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    X509* cert = SSL_get_certificate(stream.native_handle());
    if (!cert || X509_digest(cert, EVP_sha256(), digest, &size) != 1) throw std::runtime_error("cannot identify the client certificate");
    unsigned char encoded[4 * ((EVP_MAX_MD_SIZE + 2) / 3) + 1];
    const int length = EVP_EncodeBlock(encoded, digest, static_cast<int>(size));
    std::string thumbprint(reinterpret_cast<const char*>(encoded), length);
    while (!thumbprint.empty() && thumbprint.back() == '=') thumbprint.pop_back();
    for (char& c : thumbprint) c = c == '+' ? '-' : c == '/' ? '_' : c;
    request.set(http::field::authorization, "Bearer " + options.mint_token(thumbprint));
    co_return co_await Exchange(stream, request, options.max_response_bytes);
  };
  asio::io_context io;
  std::optional<HttpResponse> result;
  std::exception_ptr error;
  asio::co_spawn(io, call(), [&](std::exception_ptr e, HttpResponse response) {
    error = e;
    if (!e) result = std::move(response);
  });
  io.run_for(options.timeout);
  try {
    if (error) std::rethrow_exception(error);
  } catch (const boost::system::system_error& e) {
    throw std::runtime_error("HTTP request to " + url + " failed: " + e.code().message());
  } catch (const std::runtime_error& e) {
    throw std::runtime_error("HTTP request to " + url + " failed: " + e.what());
  }
  if (!result) throw std::runtime_error("HTTP request to " + url + " failed: no answer within " + std::to_string(options.timeout.count()) + " ms");
  return *result;
}

HttpResponse PeerHttpGet(const std::string& url, const PeerHttpOptions& options) {
  return PeerRequest(url, options, http::verb::get);
}

HttpResponse PeerHttpPost(const std::string& url, const PeerHttpOptions& options) {
  return PeerRequest(url, options, http::verb::post);
}

HttpResponse HttpGet(const std::string& url, const HttpOptions& options) {
  return Fetch(url, http::verb::get, {}, {}, RequestOptions(options));
}

HttpResponse HttpPostForm(const std::string& url, const std::vector<std::pair<std::string, std::string>>& form,
                          const HttpOptions& options) {
  std::string body;
  for (const auto& [key, value] : form) {
    if (!body.empty()) body += '&';
    body += UrlEncode(key) + "=" + UrlEncode(value);
  }
  return Fetch(url, http::verb::post, body, "application/x-www-form-urlencoded", RequestOptions(options));
}

std::string HostHeader(std::string_view host, std::string_view port, bool tls) {
  std::string out = host.find(':') != std::string_view::npos ? "[" + std::string(host) + "]" : std::string(host);
  if (!port.empty() && port != (tls ? "443" : "80")) {
    out += ':';
    out += port;
  }
  return out;
}

std::string UrlEncode(std::string_view text) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : text) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    }
  }
  return out;
}

}  // namespace hardcharger
