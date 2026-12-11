// The outbound HTTPS trust store: GizmoSQL 1.x's SystemCaCerts cases, against
// Hardcharger's FindSystemCaCertFile (server/tests/test_system_ca_certs.py runs them).
#include <gtest/gtest.h>
#include <boost/asio.hpp>
#include <boost/beast/http/error.hpp>
#include <openssl/ssl.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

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
