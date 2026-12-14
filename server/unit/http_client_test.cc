// The outbound HTTPS trust store: GizmoSQL 1.x's SystemCaCerts cases, against
// Hardcharger's FindSystemCaCertFile (server/tests/test_system_ca_certs.py runs them).
// And the request options Apache Ranger's policy download and audit use (headers, Basic
// auth, If-None-Match/304, JSON POST, millisecond timeouts, TLS files), against a loopback
// server.
#include <gtest/gtest.h>
#include <boost/asio.hpp>
#include <boost/beast/http/error.hpp>
#include <openssl/ssl.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <istream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "http_client.hpp"
#include "platform.hpp"

namespace {

// Sets an environment variable for one scope, then puts back what was there.
class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name), previous_(hardcharger::EnvUtf8(name)) {
    hardcharger::SetEnv(name, value != nullptr ? std::optional<std::string>(value) : std::nullopt);
  }
  ~ScopedEnv() { hardcharger::SetEnv(name_, previous_); }

 private:
  const char* name_;
  std::optional<std::string> previous_;
};

// A loopback HTTP/1.1 server for one test: answers each connection with what `reply` returns
// for the raw request it read (headers and body), and keeps the requests for the test to look
// at. A reply of nullopt holds the connection open without answering (until the server stops).
class LoopbackServer {
 public:
  using Reply = std::function<std::optional<std::string>(const std::string& request)>;

  explicit LoopbackServer(Reply reply)
      : reply_(std::move(reply)), acceptor_(io_, {boost::asio::ip::make_address("127.0.0.1"), 0}) {
    thread_ = std::thread([this] { Serve(); });
  }
  ~LoopbackServer() {
    stopping_ = true;
    boost::system::error_code ignored;
    // Wake the accept with a connection of our own, then drop any held one.
    boost::asio::ip::tcp::socket wake(io_);
    wake.connect(acceptor_.local_endpoint(), ignored);
    thread_.join();
  }

  std::string url(const std::string& path = "/") const {
    return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()) + path;
  }
  std::vector<std::string> requests() const {
    std::lock_guard lock(mutex_);
    return requests_;
  }

  static std::string Response(int status, const std::string& reason, const std::string& body,
                              const std::string& extra_headers = "") {
    return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nConnection: close\r\n" + extra_headers + "\r\n" + body;
  }

 private:
  void Serve() {
    std::vector<boost::asio::ip::tcp::socket> held;
    while (!stopping_) {
      boost::asio::ip::tcp::socket socket(io_);
      boost::system::error_code error;
      acceptor_.accept(socket, error);
      if (error || stopping_) break;
      boost::asio::streambuf buffer;
      const size_t head = boost::asio::read_until(socket, buffer, "\r\n\r\n", error);
      if (error) continue;
      std::string request(boost::asio::buffers_begin(buffer.data()), boost::asio::buffers_begin(buffer.data()) + head);
      buffer.consume(head);
      size_t length = 0;
      for (const char* name : {"Content-Length: ", "content-length: "}) {
        if (auto at = request.find(name); at != std::string::npos) length = std::stoul(request.substr(at + 16));
      }
      std::string body(boost::asio::buffers_begin(buffer.data()), boost::asio::buffers_end(buffer.data()));
      if (body.size() < length) {
        std::string rest(length - body.size(), '\0');
        boost::asio::read(socket, boost::asio::buffer(rest), error);
        body += rest;
      }
      request += body;
      {
        std::lock_guard lock(mutex_);
        requests_.push_back(request);
      }
      if (auto response = reply_(request)) {
        boost::asio::write(socket, boost::asio::buffer(*response), error);
      } else {
        held.push_back(std::move(socket));
      }
    }
  }

  Reply reply_;
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  mutable std::mutex mutex_;
  std::vector<std::string> requests_;
};

bool HasHeader(const std::string& request, const std::string& line) {
  return request.find("\r\n" + line + "\r\n") != std::string::npos;
}

}  // namespace

// A posted spec may be larger than the usual JSON control reply. Only the
// request carrying its size may read the larger document.
TEST(PeerHttp, ReadsALargeStageSpecWithinItsDeclaredSize) {
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;
  const std::string payload = R"({"names":")" + std::string(8 * 1024 * 1024, 'x') + R"("})";
  const std::string header = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n\r\n";

  auto fetch = [&](uint64_t limit) {
    asio::io_context io;
    tcp::acceptor listener(io, {asio::ip::address_v4::loopback(), 0});
    tcp::socket connection(io);
    asio::streambuf request;
    listener.async_accept(connection, [&](boost::system::error_code error) {
      if (error) return;
      asio::async_read_until(connection, request, "\r\n\r\n", [&](boost::system::error_code read_error, size_t) {
        if (read_error) return;
        asio::async_write(connection, std::array{asio::buffer(header), asio::buffer(payload)},
                          [](boost::system::error_code, size_t) {});
      });
    });
    const auto port = listener.local_endpoint().port();
    std::jthread serve([&](std::stop_token stop) {
      std::stop_callback shutdown(stop, [&] { io.stop(); });
      io.run();
    });
    hardcharger::PeerHttpOptions options;
    options.allow_plaintext = true;
    options.mint_token = [](const std::string&) { return "fixture"; };
    options.max_response_bytes = limit;
    return hardcharger::PeerHttpPost("http://127.0.0.1:" + std::to_string(port) + "/posted-spec", options);
  };

  auto result = fetch(payload.size());
  ASSERT_EQ(result.status, 200);
  ASSERT_EQ(result.body.size(), payload.size());
  EXPECT_TRUE(result.body == payload);
  try {
    fetch(0);  // Ordinary responses retain the default limit.
    FAIL() << "an ordinary control reply exceeded its body limit";
  } catch (const std::runtime_error& error) {
    const boost::system::error_code expected = boost::beast::http::error::body_limit;
    EXPECT_NE(std::string(error.what()).find(expected.message()), std::string::npos);
  }
}

TEST(SystemCaCerts, RespectsSslCertFileEnv) {
  const auto bundle = std::filesystem::temp_directory_path() / ("hc_ca_" + std::to_string(hardcharger::ProcessId()) + ".pem");
  std::ofstream(bundle) << "# test bundle\n";
  {
    ScopedEnv env("SSL_CERT_FILE", bundle.string().c_str());
    EXPECT_EQ(hardcharger::FindSystemCaCertFile(), bundle.string());
  }
  std::filesystem::remove(bundle);
}

#ifdef _WIN32
// Windows has no bundle file: without SSL_CERT_FILE (or with a missing one), the
// certificate store's trusted roots are used.
TEST(SystemCaCerts, IgnoresNonexistentSslCertFileEnv) {
  ScopedEnv env("SSL_CERT_FILE", "C:/definitely/does/not/exist/ca.pem");
  EXPECT_FALSE(hardcharger::FindSystemCaCertFile().has_value());
}

TEST(SystemCaCerts, FindsASystemBundle) {
  ScopedEnv env("SSL_CERT_FILE", nullptr);
  EXPECT_FALSE(hardcharger::FindSystemCaCertFile().has_value());
  SSL_CTX* context = SSL_CTX_new(TLS_client_method());
  ASSERT_NE(context, nullptr);
  EXPECT_TRUE(hardcharger::AddSystemTrustStore(context)) << "no trusted roots in the Windows certificate store";
  SSL_CTX_free(context);
}
#else
// A missing SSL_CERT_FILE is passed over for the system's bundle (1.x accepted finding
// nothing; every host this runs on has one).
TEST(SystemCaCerts, IgnoresNonexistentSslCertFileEnv) {
  ScopedEnv env("SSL_CERT_FILE", "/definitely/does/not/exist/ca.pem");
  const auto found = hardcharger::FindSystemCaCertFile();
  ASSERT_TRUE(found.has_value());
  EXPECT_NE(*found, "/definitely/does/not/exist/ca.pem");
}

TEST(SystemCaCerts, FindsASystemBundle) {
  ScopedEnv env("SSL_CERT_FILE", nullptr);
  const auto found = hardcharger::FindSystemCaCertFile();
  ASSERT_TRUE(found.has_value()) << "no system CA bundle found: the list in http_client.cc is stale for this OS";
  EXPECT_TRUE(std::ifstream(*found).good()) << *found;
}
#endif

TEST(UrlEncode, KeepsUnreservedAndEncodesTheRest) {
  EXPECT_EQ(hardcharger::UrlEncode("openid profile email"), "openid%20profile%20email");
  EXPECT_EQ(hardcharger::UrlEncode("a-b_c.d~e"), "a-b_c.d~e");
  EXPECT_EQ(hardcharger::UrlEncode("https://h:1/cb?x=1&y"), "https%3A%2F%2Fh%3A1%2Fcb%3Fx%3D1%26y");
}

TEST(BasicAuthorization, EncodesUserAndPassword) {
  // RFC 7617 section 2's example.
  EXPECT_EQ(hardcharger::BasicAuthorization("Aladdin", "open sesame"), "Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==");
  EXPECT_EQ(hardcharger::BasicAuthorization("u", "p:w"), "Basic dTpwOnc=");
  EXPECT_THROW(hardcharger::BasicAuthorization("a:b", "p"), std::invalid_argument);
}

TEST(HttpRequestOptions, SendsHeadersAndReturnsEtagAndNotModified) {
  LoopbackServer server([](const std::string& request) -> std::optional<std::string> {
    if (HasHeader(request, "If-None-Match: \"v7\"")) return LoopbackServer::Response(304, "Not Modified", "");
    return LoopbackServer::Response(200, "OK", "{\"v\":7}", "ETag: \"v7\"\r\n");
  });
  hardcharger::HttpRequestOptions options;
  options.headers = {{"Authorization", hardcharger::BasicAuthorization("svc", "pw")}};
  const auto first = hardcharger::HttpGet(server.url("/download?lastKnownVersion=-1"), options);
  EXPECT_EQ(first.status, 200);
  EXPECT_EQ(first.body, "{\"v\":7}");
  EXPECT_EQ(first.etag, "\"v7\"");

  options.headers.emplace_back("If-None-Match", first.etag);
  const auto second = hardcharger::HttpGet(server.url("/download?lastKnownVersion=7"), options);
  EXPECT_EQ(second.status, 304);
  EXPECT_TRUE(second.body.empty());

  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_TRUE(requests[0].starts_with("GET /download?lastKnownVersion=-1 HTTP/1.1\r\n")) << requests[0];
  EXPECT_TRUE(HasHeader(requests[0], "Authorization: Basic c3ZjOnB3")) << requests[0];
}

TEST(HttpRequestOptions, PostsBodyWithContentType) {
  LoopbackServer server([](const std::string&) { return LoopbackServer::Response(200, "OK", "{}"); });
  const std::string body = "[{\"reqUser\":\"alice\"}]";
  const auto response = hardcharger::HttpPost(server.url("/solr/ranger_audits/update"), body, "application/json", {});
  EXPECT_EQ(response.status, 200);
  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_TRUE(requests[0].starts_with("POST /solr/ranger_audits/update HTTP/1.1\r\n")) << requests[0];
  EXPECT_TRUE(HasHeader(requests[0], "Content-Type: application/json")) << requests[0];
  EXPECT_TRUE(requests[0].ends_with("\r\n\r\n" + body)) << requests[0];
}

TEST(HttpRequestOptions, KeepsCredentialsToTheirOrigin) {
  LoopbackServer elsewhere([](const std::string&) { return LoopbackServer::Response(200, "OK", "there"); });
  const std::string away = elsewhere.url("/landing");
  LoopbackServer origin([&](const std::string& request) -> std::optional<std::string> {
    if (request.starts_with("GET /away "))
      return LoopbackServer::Response(302, "Found", "", "Location: " + away + "\r\n");
    if (request.starts_with("GET /here "))
      return LoopbackServer::Response(307, "Temporary Redirect", "", "Location: /final\r\n");
    return LoopbackServer::Response(200, "OK", "final");
  });
  hardcharger::HttpRequestOptions options;
  options.headers = {{"Authorization", "Bearer secret"}, {"X-Trace", "1"}};

  // Same origin: the credentials follow.
  EXPECT_EQ(hardcharger::HttpGet(origin.url("/here"), options).body, "final");
  // Another origin (another port): they don't; other headers do.
  EXPECT_EQ(hardcharger::HttpGet(origin.url("/away"), options).body, "there");

  const auto at_origin = origin.requests();
  ASSERT_EQ(at_origin.size(), 3u);
  EXPECT_TRUE(HasHeader(at_origin[1], "Authorization: Bearer secret")) << at_origin[1];
  const auto at_elsewhere = elsewhere.requests();
  ASSERT_EQ(at_elsewhere.size(), 1u);
  EXPECT_EQ(at_elsewhere[0].find("Authorization"), std::string::npos) << at_elsewhere[0];
  EXPECT_TRUE(HasHeader(at_elsewhere[0], "X-Trace: 1")) << at_elsewhere[0];
}

TEST(HttpRequestOptions, CanLeaveRedirectsToTheCaller) {
  LoopbackServer server([](const std::string&) {
    return LoopbackServer::Response(302, "Found", "", "Location: http://127.0.0.1:1/never\r\n");
  });
  hardcharger::HttpRequestOptions options;
  options.follow_redirects = false;
  const auto response = hardcharger::HttpGet(server.url(), options);
  EXPECT_EQ(response.status, 302);
  EXPECT_EQ(response.location, "http://127.0.0.1:1/never");
}

TEST(HttpRequestOptions, TimesOutInMilliseconds) {
  LoopbackServer server([](const std::string&) { return std::nullopt; });
  hardcharger::HttpRequestOptions options;
  options.timeout = std::chrono::milliseconds(200);
  const auto start = std::chrono::steady_clock::now();
  try {
    hardcharger::HttpGet(server.url(), options);
    FAIL() << "expected a timeout";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("no answer within 200ms"), std::string::npos) << e.what();
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
}

TEST(HttpRequestOptions, RefusesHeaderInjection) {
  hardcharger::HttpRequestOptions options;
  options.headers = {{"X-Ok", "a\r\nX-Injected: 1"}};
  EXPECT_THROW(hardcharger::HttpGet("http://127.0.0.1:1/", options), std::invalid_argument);
  options.headers = {{"X-Bad\nName", "v"}};
  EXPECT_THROW(hardcharger::HttpGet("http://127.0.0.1:1/", options), std::invalid_argument);
  options.headers = {};
  EXPECT_THROW(hardcharger::HttpPost("http://127.0.0.1:1/", "{}", "application/json\r\nX: y", options),
               std::invalid_argument);
}

TEST(HttpRequestOptions, RefusesUnusableTlsFiles) {
  hardcharger::HttpRequestOptions options;
  options.tls.client_cert_file = "/nonexistent/client.pem";  // without its key
  EXPECT_THROW(hardcharger::HttpGet("https://127.0.0.1:1/", options), std::invalid_argument);

  options.tls = {};
  options.tls.ca_file = "/nonexistent/ca.pem";
  EXPECT_THROW(hardcharger::HttpGet("https://127.0.0.1:1/", options), std::invalid_argument);

  options.tls = {};
  options.tls.client_cert_file = "/nonexistent/client.pem";
  options.tls.client_key_file = "/nonexistent/client.key";
  EXPECT_THROW(hardcharger::HttpGet("https://127.0.0.1:1/", options), std::invalid_argument);
}

// The Host header names the port unless it is the scheme's default, and brackets an IPv6
// literal (RFC 9110 section 7.2); a provider that builds URLs from Host relies on both.
TEST(HostHeader, NamesANonDefaultPortAndBracketsIpv6) {
  using hardcharger::HostHeader;
  EXPECT_EQ(HostHeader("idp.example.test", "80", false), "idp.example.test");
  EXPECT_EQ(HostHeader("idp.example.test", "443", true), "idp.example.test");
  EXPECT_EQ(HostHeader("idp.example.test", "443", false), "idp.example.test:443");
  EXPECT_EQ(HostHeader("idp.example.test", "80", true), "idp.example.test:80");
  EXPECT_EQ(HostHeader("127.0.0.1", "55348", false), "127.0.0.1:55348");
  EXPECT_EQ(HostHeader("127.0.0.1", "8443", true), "127.0.0.1:8443");
  EXPECT_EQ(HostHeader("::1", "8080", false), "[::1]:8080");
  EXPECT_EQ(HostHeader("2001:db8::7", "443", true), "[2001:db8::7]");
  EXPECT_EQ(HostHeader("idp.example.test", "", true), "idp.example.test");
}
