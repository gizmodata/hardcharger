// The server's own outbound HTTP(S) calls: OpenID Connect discovery, JWKS, and the
// OAuth code exchange. HTTPS servers are verified against the system's CA bundle.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hardcharger {

// The system's CA bundle: $SSL_CERT_FILE when it names a readable file, else the first
// well-known bundle that exists (Debian/Ubuntu/Alpine, RHEL/Amazon Linux, OpenSUSE,
// macOS and Homebrew). Portable builds can't rely on OpenSSL's compiled-in directory,
// which is a build-time path; nullopt when none is found.
std::optional<std::string> FindSystemCaCertFile();

struct HttpResponse {
  int status = 0;
  std::string body;
  std::string location;  // a redirect's Location
};

struct HttpOptions {
  std::chrono::seconds timeout{10};
  // A PEM file of CA certificates trusted for this call's HTTPS servers in addition to the
  // system's (an identity provider whose certificate a private CA issued). Verification
  // stays on either way.
  std::string ca_file;
};

// GET `url`, or POST `form` (application/x-www-form-urlencoded) to it; follows up to five
// redirects. Throws std::runtime_error when the server can't be reached, its certificate
// doesn't verify, or the call takes longer than `options.timeout`.
HttpResponse HttpGet(const std::string& url, const HttpOptions& options = {});
HttpResponse HttpPostForm(const std::string& url, const std::vector<std::pair<std::string, std::string>>& form,
                          const HttpOptions& options = {});

// A GET from one node to another over the cluster port's mutual TLS, checked as the nodes check
// each other: only the cluster CA is trusted (and its CRLs), this node shows its own certificate,
// and the server's certificate must name a node of `cluster_id` (and `node_name`, when given).
// The token bound to the active client certificate goes in the Authorization header. No redirects. Throws std::runtime_error when the
// node can't be reached, its certificate is refused, or the call takes longer than `timeout`.
struct PeerHttpOptions {
  std::string ca_file, cert_file, key_file, crl_file;
  bool names_only = false;  // node identities are subject CNs (cluster_identity_source = subject_cn)
  std::string cluster_id;
  std::string node_name;
  std::function<std::string(const std::string& thumbprint)> mint_token;
  bool allow_plaintext = false;  // explicitly configured development cluster, POST only
  std::chrono::milliseconds timeout{10000};
  uint64_t max_response_bytes = 0;  // zero uses Beast's normal response limit
  // Told why when the server's certificate is refused (it does not verify, is revoked, or names
  // another cluster or node), before the call throws.
  std::function<void(const std::string& why)> on_certificate_refused;
};
HttpResponse PeerHttpGet(const std::string& url, const PeerHttpOptions& options);
HttpResponse PeerHttpPost(const std::string& url, const PeerHttpOptions& options);

// The Host header for a request to `host` (an IPv6 literal without its brackets) on `port`
// (RFC 9110 section 7.2): the IPv6 literal in brackets, and ":port" unless the port is the
// scheme's default (80 for http, 443 for https). A server that builds URLs from Host, as
// identity providers do for their discovery documents, then names the port it was reached on.
std::string HostHeader(std::string_view host, std::string_view port, bool tls);

// Percent-encodes `text` for a query string or form value (RFC 3986 unreserved kept).
std::string UrlEncode(std::string_view text);

}  // namespace hardcharger
