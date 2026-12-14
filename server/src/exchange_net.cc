#include "exchange_net.hpp"
#include "cluster.hpp"
#include "platform.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

namespace hardcharger::exchange {

namespace {

using Clock = std::chrono::steady_clock;

// Sockets on POSIX and Winsock: the few calls whose names, types or error reporting differ.
#ifdef _WIN32
SOCKET Native(SocketHandle s) { return static_cast<SOCKET>(s); }
int SocketErrno() { return WSAGetLastError(); }
// A non-blocking call that would block (or a connect still in progress).
bool WouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAEINPROGRESS; }
std::string SocketErrorText(int e) {
  char buf[256] = {0};
  const DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                 static_cast<DWORD>(e), 0, buf, sizeof(buf), nullptr);
  std::string text(buf, n);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '.')) text.pop_back();
  return text.empty() ? "socket error " + std::to_string(e) : text;
}
void CloseSocket(SocketHandle s) { closesocket(Native(s)); }
int PollSockets(pollfd* fds, size_t n, int timeout_ms) { return WSAPoll(fds, static_cast<ULONG>(n), timeout_ms); }
pollfd PollFor(SocketHandle s, short events) { return pollfd{Native(s), events, 0}; }
// Not handed to child processes (the POSIX side sets FD_CLOEXEC).
void NoInherit(SocketHandle s) { SetHandleInformation(reinterpret_cast<HANDLE>(Native(s)), HANDLE_FLAG_INHERIT, 0); }
bool SetNonBlocking(SocketHandle s, bool on) {
  u_long mode = on ? 1 : 0;
  return ioctlsocket(Native(s), FIONBIO, &mode) == 0;
}
#else
int Native(SocketHandle s) { return s; }
int SocketErrno() { return errno; }
bool WouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINTR || e == EINPROGRESS; }
std::string SocketErrorText(int e) { return std::strerror(e); }
void CloseSocket(SocketHandle s) { close(s); }
int PollSockets(pollfd* fds, size_t n, int timeout_ms) { return poll(fds, static_cast<nfds_t>(n), timeout_ms); }
pollfd PollFor(SocketHandle s, short events) { return pollfd{s, events, 0}; }
void NoInherit(SocketHandle s) { fcntl(s, F_SETFD, FD_CLOEXEC); }
bool SetNonBlocking(SocketHandle s, bool on) {
  const int flags = fcntl(s, F_GETFL, 0);
  return fcntl(s, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
}
#endif
SocketHandle OpenSocket(int family, int type, int protocol) {
  const auto s = static_cast<SocketHandle>(socket(family, type, protocol));
  if (s != kNoSocket) NoInherit(s);
  return s;
}
// send/recv of at most 1 GiB (Winsock takes an int length).
long SendSome(SocketHandle s, const char* data, size_t n) {
  const int length = static_cast<int>(std::min<size_t>(n, 1u << 30));
#ifdef MSG_NOSIGNAL
  return static_cast<long>(send(Native(s), data, length, MSG_NOSIGNAL));
#else
  return static_cast<long>(send(Native(s), data, length, 0));
#endif
}
long RecvSome(SocketHandle s, char* out, size_t n) {
  return static_cast<long>(recv(Native(s), out, static_cast<int>(std::min<size_t>(n, 1u << 30)), 0));
}
template <typename T>
void SetOption(SocketHandle s, int level, int name, const T& value) {
  setsockopt(Native(s), level, name, reinterpret_cast<const char*>(&value), static_cast<socklen_t>(sizeof(value)));
}

enum WireKind : uint8_t { kWireHeartbeat = 10, kWireHello = 11, kWireProof = 12 };
constexpr uint32_t kMaxHeader = 64 * 1024;
constexpr uint64_t kMaxPayload = 1ull << 30;
constexpr size_t kTagBytes = 16;
constexpr size_t kNonceBytes = 16;

void PutU8(std::string& out, uint8_t v) { out.push_back(static_cast<char>(v)); }
void PutU16(std::string& out, uint16_t v) { out.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
void PutU32(std::string& out, uint32_t v) { out.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
void PutU64(std::string& out, uint64_t v) { out.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
void PutStr16(std::string& out, const std::string& s) {
  PutU16(out, static_cast<uint16_t>(std::min<size_t>(s.size(), 65535)));
  out.append(s.data(), std::min<size_t>(s.size(), 65535));
}
void PutStr32(std::string& out, const std::string& s) {
  PutU32(out, static_cast<uint32_t>(s.size()));
  out.append(s);
}

struct Reader {
  const std::string& in;
  size_t at = 0;
  template <typename T>
  T Get() {
    if (in.size() - at < sizeof(T)) throw std::runtime_error("truncated frame header");
    T v;
    std::memcpy(&v, in.data() + at, sizeof(T));
    at += sizeof(T);
    return v;
  }
  std::string Bytes(size_t n) {
    if (in.size() - at < n) throw std::runtime_error("truncated frame header");
    std::string s(in.data() + at, n);
    at += n;
    return s;
  }
  std::string Str16() { return Bytes(Get<uint16_t>()); }
  std::string Str32() {
    auto n = Get<uint32_t>();
    if (n > kMaxHeader) throw std::runtime_error("frame header string too long");
    return Bytes(n);
  }
};

// The 8-byte prefix of every frame: header length, payload length.
std::string Prefix(uint32_t header, uint32_t payload) {
  std::string out;
  PutU32(out, header);
  PutU32(out, payload);
  return out;
}

std::string EncodeHeader(const Frame& f, const std::string& tag) {
  std::string h;
  PutU8(h, static_cast<uint8_t>(f.kind));
  h.append(tag.data(), kTagBytes);
  PutStr16(h, f.key.statement);
  PutU32(h, f.key.exchange);
  PutU32(h, f.partition);
  PutU64(h, f.sequence);
  PutU64(h, f.rows);
  PutU64(h, f.credit);
  PutU32(h, f.attempt);
  PutU64(h, static_cast<uint64_t>(f.task));
  PutU32(h, f.format.layout);
  PutU64(h, f.format.duckdb);
  PutU32(h, static_cast<uint32_t>(f.counts.size()));
  for (const auto& c : f.counts) {
    PutU32(h, c.partition);
    PutU64(h, c.rows);
    PutU64(h, c.batches);
  }
  PutStr32(h, f.error.substr(0, 4096));
  return h;
}

std::string LastSslError() {
  const unsigned long e = ERR_get_error();
  if (e == 0) return SocketErrorText(SocketErrno());
  char buf[256];
  ERR_error_string_n(e, buf, sizeof(buf));
  ERR_clear_error();
  return buf;
}

void SetKeepAlive(SocketHandle fd, std::chrono::milliseconds timeout) {
  int one = 1;
  SetOption(fd, IPPROTO_TCP, TCP_NODELAY, one);
  SetOption(fd, SOL_SOCKET, SO_KEEPALIVE, one);
  int idle = std::max<int>(1, static_cast<int>(timeout.count() / 3000));
  int interval = std::max<int>(1, idle / 3);
  int count = 3;
#ifdef __APPLE__
  SetOption(fd, IPPROTO_TCP, TCP_KEEPALIVE, idle);
#elif defined(TCP_KEEPIDLE)  // Linux; Windows 10 1709+ (seconds, as here)
  SetOption(fd, IPPROTO_TCP, TCP_KEEPIDLE, idle);
#endif
#ifdef TCP_KEEPINTVL
  SetOption(fd, IPPROTO_TCP, TCP_KEEPINTVL, interval);
#endif
#ifdef TCP_KEEPCNT
  SetOption(fd, IPPROTO_TCP, TCP_KEEPCNT, count);
#endif
#ifdef TCP_USER_TIMEOUT
  unsigned int user_timeout = static_cast<unsigned int>(timeout.count());
  SetOption(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, user_timeout);
#elif defined(_WIN32) && defined(TCP_MAXRTMS)
  // Windows' counterpart: how long unacknowledged data is retransmitted before the connection is dropped (ms).
  DWORD max_rt_ms = static_cast<DWORD>(timeout.count());
  SetOption(fd, IPPROTO_TCP, TCP_MAXRTMS, max_rt_ms);
#endif
#ifdef SO_NOSIGPIPE
  SetOption(fd, SOL_SOCKET, SO_NOSIGPIPE, one);
#endif
  (void)interval;
  (void)count;
}

// A wake-up channel, both ends non-blocking (the reader drains it after poll; a full channel already wakes).
// POSIX: a pipe. Windows, where poll (WSAPoll) takes sockets only: one UDP socket on the loopback connected to
// itself, so wake[0] == wake[1].
bool WakePipe(SocketHandle fds[2]) {
#ifdef _WIN32
  const SocketHandle s = OpenSocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == kNoSocket) return false;
  sockaddr_in self{};
  self.sin_family = AF_INET;
  self.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int length = static_cast<int>(sizeof(self));
  if (bind(Native(s), reinterpret_cast<sockaddr*>(&self), length) != 0 ||
      getsockname(Native(s), reinterpret_cast<sockaddr*>(&self), &length) != 0 ||
      connect(Native(s), reinterpret_cast<sockaddr*>(&self), length) != 0 || !SetNonBlocking(s, true)) {
    CloseSocket(s);
    return false;
  }
  fds[0] = fds[1] = s;
  return true;
#else
  int p[2];
  if (pipe(p) != 0) return false;
  for (int i = 0; i < 2; ++i) {
    SetNonBlocking(p[i], true);
    NoInherit(p[i]);
    fds[i] = p[i];
  }
  return true;
#endif
}
void WakeSignal(SocketHandle w) {
  if (w == kNoSocket) return;
  char c = 1;
#ifdef _WIN32
  send(Native(w), &c, 1, 0);
#else
  (void)!write(w, &c, 1);
#endif
}
void WakeDrain(SocketHandle r) {
  char drain[64];
#ifdef _WIN32
  while (recv(Native(r), drain, static_cast<int>(sizeof(drain)), 0) > 0) {
  }
#else
  while (read(r, drain, sizeof(drain)) > 0) {
  }
#endif
}
void WakeClose(SocketHandle fds[2]) {
  if (fds[0] != kNoSocket) CloseSocket(fds[0]);
  if (fds[1] != kNoSocket && fds[1] != fds[0]) CloseSocket(fds[1]);
  fds[0] = fds[1] = kNoSocket;
}

void SetBlocking(SocketHandle fd, bool blocking, std::chrono::milliseconds timeout) {
  SetNonBlocking(fd, !blocking);
#ifdef _WIN32
  DWORD ms = blocking ? static_cast<DWORD>(timeout.count()) : 0;  // Winsock: a DWORD of milliseconds
  SetOption(fd, SOL_SOCKET, SO_RCVTIMEO, ms);
  SetOption(fd, SOL_SOCKET, SO_SNDTIMEO, ms);
#else
  timeval tv{};
  if (blocking) {
    tv.tv_sec = static_cast<long>(timeout.count() / 1000);
    tv.tv_usec = static_cast<int>((timeout.count() % 1000) * 1000);
  }
  SetOption(fd, SOL_SOCKET, SO_RCVTIMEO, tv);
  SetOption(fd, SOL_SOCKET, SO_SNDTIMEO, tv);
#endif
}

// The node a certificate names: SAN URI hardcharger://<cluster>/<node>, or (names_only) its subject CN.
bool CertificateNode(SSL* ssl, bool names_only, std::string& cluster, std::string& node) {
  X509* cert = SSL_get1_peer_certificate(ssl);
  if (!cert) return false;
  bool found = false;
  if (names_only) {
    char cn[512] = {0};
    if (X509_NAME_get_text_by_NID(X509_get_subject_name(cert), NID_commonName, cn, sizeof(cn)) > 0) {
      node = cn;
      found = true;
    }
  } else if (auto* names = static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr))) {
    for (int i = 0; i < sk_GENERAL_NAME_num(names) && !found; ++i) {
      const GENERAL_NAME* name = sk_GENERAL_NAME_value(names, i);
      if (name->type != GEN_URI) continue;
      const auto* data = ASN1_STRING_get0_data(name->d.uniformResourceIdentifier);
      std::string uri(reinterpret_cast<const char*>(data), ASN1_STRING_length(name->d.uniformResourceIdentifier));
      const auto identity = ParseNodeIdentityUri(uri);
      if (!identity) continue;
      cluster = identity->first;
      node = identity->second;
      found = true;
    }
    GENERAL_NAMES_free(names);
  }
  X509_free(cert);
  return found;
}

// Every PEM item of one kind in a file.
template <class T, class Read, class Free>
std::vector<T*> ReadPemAll(const std::string& path, const char* what, Read read, Free free_one) {
  BIO* bio = BIO_new_file(path.c_str(), "r");
  if (bio == nullptr) throw std::runtime_error(std::string("cannot read the ") + what + " file " + path);
  std::vector<T*> items;
  while (T* item = read(bio, nullptr, nullptr, nullptr)) items.push_back(item);
  const unsigned long last = ERR_peek_last_error();
  const bool clean_end = ERR_GET_LIB(last) == ERR_LIB_PEM && ERR_GET_REASON(last) == PEM_R_NO_START_LINE;
  ERR_clear_error();
  BIO_free(bio);
  if (!clean_end && last != 0) {
    for (T* item : items) free_one(item);
    throw std::runtime_error(std::string("the ") + what + " file " + path + " has an entry that cannot be read");
  }
  return items;
}

struct CrlNumber {
  ASN1_INTEGER* value = nullptr;
  ~CrlNumber() { ASN1_INTEGER_free(value); }
};

// Of two CRLs of one issuer, whether `a` is the newer: the higher CRL Number when both have one, else the later
// thisUpdate.
bool NewerCrl(X509_CRL* a, X509_CRL* b) {
  CrlNumber na{static_cast<ASN1_INTEGER*>(X509_CRL_get_ext_d2i(a, NID_crl_number, nullptr, nullptr))};
  CrlNumber nb{static_cast<ASN1_INTEGER*>(X509_CRL_get_ext_d2i(b, NID_crl_number, nullptr, nullptr))};
  if (na.value != nullptr && nb.value != nullptr) return ASN1_INTEGER_cmp(na.value, nb.value) > 0;
  return ASN1_TIME_compare(X509_CRL_get0_lastUpdate(a), X509_CRL_get0_lastUpdate(b)) > 0;
}

std::string NameDer(const X509_NAME* name) {
  unsigned char* der = nullptr;
  const int length = i2d_X509_NAME(name, &der);
  std::string out(reinterpret_cast<const char*>(der), static_cast<size_t>(std::max(length, 0)));
  OPENSSL_free(der);
  return out;
}

// The CRL file into `store`, as the cluster port loads it: per issuer only the newest CRL; one whose issuer is a
// cluster CA must be signed by that CA's key; a delta CRL is refused (OpenSSL would mostly ignore it). Throws on a
// file that can't be used. Returns the earliest nextUpdate kept.
std::chrono::system_clock::time_point LoadCrls(X509_STORE* store, const std::string& path, const std::string& ca_path) {
  auto crls = ReadPemAll<X509_CRL>(path, "CRL", PEM_read_bio_X509_CRL, X509_CRL_free);
  std::shared_ptr<void> free_crls(nullptr, [&crls](void*) { for (auto* c : crls) X509_CRL_free(c); });
  if (crls.empty()) throw std::runtime_error("the CRL file " + path + " holds no certificate revocation list");
  auto cas = ReadPemAll<X509>(ca_path, "cluster CA", PEM_read_bio_X509, X509_free);
  std::shared_ptr<void> free_cas(nullptr, [&cas](void*) { for (auto* c : cas) X509_free(c); });
  std::map<std::string, X509_CRL*> newest;
  for (X509_CRL* crl : crls) {
    const X509_NAME* issuer = X509_CRL_get_issuer(crl);
    bool known = false, verified = false;
    for (X509* ca : cas) {
      if (X509_NAME_cmp(X509_get_subject_name(ca), issuer) != 0) continue;
      known = true;
      if (EVP_PKEY* key = X509_get0_pubkey(ca); key != nullptr && X509_CRL_verify(crl, key) == 1) verified = true;
    }
    ERR_clear_error();
    if (known && !verified) throw std::runtime_error("a CRL in " + path + " is not signed by the CA it names as its issuer");
    if (CrlNumber delta{static_cast<ASN1_INTEGER*>(X509_CRL_get_ext_d2i(crl, NID_delta_crl, nullptr, nullptr))};
        delta.value != nullptr) {
      throw std::runtime_error(path + " holds a delta CRL: delta CRLs are not supported; use a full CRL");
    }
    X509_CRL*& kept = newest[NameDer(issuer)];
    if (kept == nullptr || NewerCrl(crl, kept)) kept = crl;
  }
  auto next_update = std::chrono::system_clock::time_point::max();
  for (auto& [issuer, crl] : newest) {
    if (const ASN1_TIME* next = X509_CRL_get0_nextUpdate(crl)) {
      int days = 0, seconds = 0;
      if (ASN1_TIME_diff(&days, &seconds, nullptr, next) == 1) {
        next_update = std::min(next_update, std::chrono::system_clock::now() + std::chrono::hours(24) * days +
                                                std::chrono::seconds(seconds));
      }
    }
    if (X509_STORE_add_crl(store, crl) != 1) throw std::runtime_error("cannot use a CRL in " + path + ": " + LastSslError());
  }
  return next_update;
}

// The exchange's TLS context from the node's files (throws when they can't be used).
std::shared_ptr<SSL_CTX> BuildTlsContext(const NetworkOptions& options, std::chrono::system_clock::time_point& next_update) {
  std::shared_ptr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()), SSL_CTX_free);
  if (!ctx) throw std::runtime_error("no TLS context: " + LastSslError());
  SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
  SSL_CTX_set_options(ctx.get(), SSL_OP_NO_RENEGOTIATION);
  SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  if (SSL_CTX_use_certificate_chain_file(ctx.get(), options.cert.c_str()) != 1 ||
      SSL_CTX_use_PrivateKey_file(ctx.get(), options.key.c_str(), SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_check_private_key(ctx.get()) != 1)
    throw std::runtime_error("the node certificate or key can't be used: " + LastSslError());
  if (SSL_CTX_load_verify_locations(ctx.get(), options.ca_cert.c_str(), nullptr) != 1)
    throw std::runtime_error("the cluster CA can't be read: " + LastSslError());
  SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
  next_update = std::chrono::system_clock::time_point::max();
  if (!options.crl_file.empty()) {
    X509_STORE* store = SSL_CTX_get_cert_store(ctx.get());
    next_update = LoadCrls(store, options.crl_file, options.ca_cert);
    // Every certificate of the chain: a revoked intermediate CA revokes what it issued.
    X509_STORE_set_flags(store, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
  }
  return ctx;
}

// A peer's address without its port, for the cap on connections not through their handshake.
std::string AddressText(const sockaddr_storage& from) {
  char text[INET6_ADDRSTRLEN] = {0};
  if (from.ss_family == AF_INET6) {
    inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(&from)->sin6_addr, text, sizeof(text));
  } else if (from.ss_family == AF_INET) {
    inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(&from)->sin_addr, text, sizeof(text));
  }
  return text;
}

}  // namespace

bool PeerCertificateNode(SSL* ssl, bool names_only, std::string& cluster, std::string& node) {
  return CertificateNode(ssl, names_only, cluster, node);
}

std::chrono::system_clock::time_point LoadPeerCrls(X509_STORE* store, const std::string& path, const std::string& ca_path) {
  return LoadCrls(store, path, ca_path);
}

std::string HmacSha256(const std::string& key, const std::string& data) {
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char*>(data.data()),
       data.size(), out, &length);
  return std::string(reinterpret_cast<const char*>(out), length);
}

bool TcpReachable(const std::string& endpoint, std::chrono::milliseconds timeout) {
  const auto colon = endpoint.rfind(':');
  if (colon == std::string::npos) return false;
  std::string host = endpoint.substr(0, colon);
  if (host.size() > 1 && host.front() == '[') host = host.substr(1, host.size() - 2);
  const std::string port = endpoint.substr(colon + 1);
#ifdef _WIN32
  // Winsock counts its users; this probe may run where no ExchangeNetwork has started it.
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
  struct Cleanup {
    ~Cleanup() { WSACleanup(); }
  } cleanup;
#endif
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || !found) return false;
  bool ok = false;
  for (addrinfo* a = found; a && !ok; a = a->ai_next) {
    const SocketHandle fd = OpenSocket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd == kNoSocket) continue;
    SetNonBlocking(fd, true);
    if (connect(Native(fd), a->ai_addr, static_cast<socklen_t>(a->ai_addrlen)) == 0) {
      ok = true;
    } else if (WouldBlock(SocketErrno())) {
      pollfd p = PollFor(fd, POLLOUT);
      if (PollSockets(&p, 1, static_cast<int>(timeout.count())) == 1) {
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(Native(fd), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
        ok = err == 0;
      }
    }
    CloseSocket(fd);
  }
  freeaddrinfo(found);
  return ok;
}

// ---------------------------------------------------------------------------------------------------------------

struct ExchangeNetwork::Conn {
  bool outgoing = false;
  NodeId peer_id = 0;
  std::string peer_name;
  std::string address;   // dial target (outgoing)
  uint64_t epoch = 0;    // the peer's epoch this connection belongs to
  SocketHandle fd = kNoSocket;
  SSL* ssl = nullptr;
  // The connection's wake pipe: made before its thread starts, polled by that thread, and
  // closed by it when it ends. Any thread may wake it (Wake), so writing to it and closing it
  // happen under wake_mu, and nothing is written once it is closed (its numbers may belong
  // to another file by then).
  SocketHandle wake[2] = {kNoSocket, kNoSocket};
  std::mutex wake_mu;
  bool wake_closed = false;  // guarded by wake_mu
  std::atomic<bool> closed{false};
  std::atomic<bool> finished{false};
  bool established = false;
  bool reported = false;  // guarded by the network's mutex_
  std::thread thread;
  // TLS: the peer's certificate (and the chain it sent) as checked at the handshake, under TLS context
  // `tls_generation`, good until `verified_until` (a CRL's nextUpdate); guarded by the network's mutex_ once
  // established.
  X509* peer_leaf = nullptr;
  STACK_OF(X509)* peer_chain = nullptr;
  uint64_t tls_generation = 0;
  std::chrono::system_clock::time_point verified_until = std::chrono::system_clock::time_point::max();
  // An incoming connection's place among those not through their handshake (unauthenticated_mutex_).
  std::string unauthenticated_address;
  bool unauthenticated = false;

  Conn() = default;
  Conn(const Conn&) = delete;
  Conn& operator=(const Conn&) = delete;
  ~Conn() {
    if (peer_leaf) X509_free(peer_leaf);
    if (peer_chain) sk_X509_pop_free(peer_chain, X509_free);
  }

  struct Out {
    std::string head;  // prefix + header
    std::shared_ptr<const std::string> payload;
    uint64_t data_bytes = 0;
  };
  std::mutex mu;
  std::condition_variable room;
  std::deque<Out> queue;
  uint64_t queued = 0;

  void Wake() {
    std::lock_guard<std::mutex> lock(wake_mu);
    if (!wake_closed) WakeSignal(wake[1]);
  }
  void CloseWake() {
    std::lock_guard<std::mutex> lock(wake_mu);
    wake_closed = true;
    WakeClose(wake);
  }
  void Close() {
    closed = true;
    Wake();
    room.notify_all();
  }
};

struct ExchangeNetwork::Peer {
  NodeId id = 0;
  std::string name;
  std::string address;
  uint64_t epoch = 0;
  bool lost = false;  // reported lost, no statement registered since
  std::shared_ptr<Conn> out, in;
};

struct ExchangeNetwork::Grant {
  std::string statement;
  std::string secret;
  int refs = 0;
  std::map<NodeId, std::string> tags;     // every participant's tag
  std::map<NodeId, uint64_t> epochs;      // the peers' epochs at registration
};

struct ExchangeNetwork::Tls {
  struct Watched {
    std::string path;
    std::filesystem::file_time_type mtime{};
    uintmax_t size = 0;
    std::filesystem::path target;
  };
  std::mutex mutex;
  std::shared_ptr<SSL_CTX> context;
  uint64_t generation = 0;
  std::chrono::system_clock::time_point crl_next_update = std::chrono::system_clock::time_point::max();
  Clock::time_point checked{};
  std::vector<Watched> watched;
};

// An incoming connection in its TLS handshake, on the listener's thread.
struct ExchangeNetwork::PreAuth {
  std::shared_ptr<Conn> conn;
  Clock::time_point deadline;
  short events = POLLIN;
};

struct ExchangeNetwork::Pending {
  Clock::time_point first;
  uint64_t bytes = 0;
  struct Item {
    NodeId from;
    Frame frame;
    std::string tag;
  };
  std::vector<Item> items;
};

ExchangeNetwork::ExchangeNetwork(NetworkOptions options) : options_(std::move(options)) {
#ifdef _WIN32
  // Winsock counts its users: this network is one, until its destructor.
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) throw std::runtime_error("exchange network: Winsock did not start");
#endif
  self_id_ = IdOf(options_.node_name);
}

ExchangeNetwork::~ExchangeNetwork() {
  Stop();
#ifdef _WIN32
  WSACleanup();
#endif
}

void ExchangeNetwork::Log(bool warning, const std::string& message,
                          std::vector<std::pair<std::string, std::string>> fields) {
  if (options_.log) options_.log(warning, message, fields);
}

NodeId ExchangeNetwork::IdOf(const std::string& name) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto [it, inserted] = ids_.emplace(name, static_cast<NodeId>(names_.size()));
  if (inserted) names_.push_back(name);
  return it->second;
}

std::string ExchangeNetwork::NodeName(NodeId node) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return node < names_.size() ? names_[node] : std::to_string(node);
}

std::string ExchangeNetwork::endpoint() const {
  return options_.advertise_host + ":" + std::to_string(port_);
}

NetworkStats ExchangeNetwork::stats() const {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  return stats_;
}

void ExchangeNetwork::Attach(FrameHandler* handler) {
  std::vector<std::string> statements;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    handler_ = handler;
    for (auto& [s, p] : pending_) statements.push_back(s);
  }
  for (auto& s : statements) ReplayPending(s);
}

void ExchangeNetwork::Start() {
#if !defined(__APPLE__) && !defined(_WIN32)
  // OpenSSL writes to the socket with write(): a peer that went away must be an error, not SIGPIPE.
  std::signal(SIGPIPE, SIG_IGN);
#endif
  tls_ = std::make_unique<Tls>();
  if (options_.tls) {
    try {
      tls_->context = BuildTlsContext(options_, tls_->crl_next_update);
    } catch (const std::exception& e) {
      throw std::runtime_error(std::string("exchange network: ") + e.what());
    }
    tls_->generation = 1;
    tls_->checked = Clock::now();
    for (const std::string& path : {options_.cert, options_.key, options_.ca_cert, options_.crl_file}) {
      if (path.empty()) continue;
      Tls::Watched watched;
      watched.path = path;
      std::error_code ec;
      watched.mtime = std::filesystem::last_write_time(PathFromUtf8(path), ec);
      watched.size = ec ? 0 : std::filesystem::file_size(PathFromUtf8(path), ec);
      watched.target = ec ? std::filesystem::path() : std::filesystem::canonical(PathFromUtf8(path), ec);
      tls_->watched.push_back(std::move(watched));
    }
    if (!options_.crl_file.empty()) Log(false, "exchange network: loaded the cluster CRL file", {{"file", options_.crl_file}});
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  addrinfo* found = nullptr;
  const std::string port = std::to_string(options_.port);
  if (getaddrinfo(options_.bind_host.c_str(), port.c_str(), &hints, &found) != 0 || !found)
    throw std::runtime_error("exchange network: can't resolve " + options_.bind_host);
  std::string error = "no address";
  for (auto* a = found; a; a = a->ai_next) {
    const SocketHandle fd = OpenSocket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd == kNoSocket) continue;
    int one = 1;
#ifdef _WIN32
    // Winsock's SO_REUSEADDR lets another socket take a port in use; exclusive use is the POSIX meaning.
    SetOption(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, one);
#else
    SetOption(fd, SOL_SOCKET, SO_REUSEADDR, one);
#endif
    if (bind(Native(fd), a->ai_addr, static_cast<socklen_t>(a->ai_addrlen)) == 0 && listen(Native(fd), 128) == 0) {
      listen_fd_ = fd;
      break;
    }
    error = SocketErrorText(SocketErrno());
    CloseSocket(fd);
  }
  freeaddrinfo(found);
  if (listen_fd_ == kNoSocket) throw std::runtime_error("exchange network: can't listen on " + options_.bind_host + ":" + port + ": " + error);
  sockaddr_storage bound{};
  socklen_t length = sizeof(bound);
  getsockname(Native(listen_fd_), reinterpret_cast<sockaddr*>(&bound), &length);
  port_ = ntohs(bound.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6*>(&bound)->sin6_port
                                            : reinterpret_cast<sockaddr_in*>(&bound)->sin_port);
  if (!WakePipe(wake_)) throw std::runtime_error("exchange network: no pipe");
  listener_ = std::thread([this] { ListenLoop(); });
  Log(false, "exchange network listening",
      {{"endpoint", endpoint()}, {"tls", options_.tls ? "on" : "off"},
       {"node_timeout_ms", std::to_string(options_.peer_timeout.count())},
       {"heartbeat_ms", std::to_string(options_.heartbeat.count())}});
}

void ExchangeNetwork::Stop() {
  if (stopping_.exchange(true)) return;
  WakeSignal(wake_[1]);
  if (listener_.joinable()) listener_.join();
  std::vector<std::shared_ptr<Conn>> conns;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    conns.swap(conns_);
    peers_.clear();
  }
  for (auto& c : conns) c->Close();
  for (auto& c : conns)
    if (c->thread.joinable()) c->thread.join();
  if (listen_fd_ != kNoSocket) CloseSocket(listen_fd_);
  listen_fd_ = kNoSocket;
  WakeClose(wake_);
  if (tls_) {
    std::lock_guard<std::mutex> lock(tls_->mutex);
    tls_->context.reset();
  }
}

std::shared_ptr<SSL_CTX> ExchangeNetwork::TlsContext(uint64_t* generation, std::chrono::system_clock::time_point* next_update) {
  std::string reloaded, failed;
  std::shared_ptr<SSL_CTX> context;
  {
    std::lock_guard<std::mutex> lock(tls_->mutex);
    const auto now = Clock::now();
    if (tls_->context && now - tls_->checked >= options_.tls_check_interval) {
      tls_->checked = now;
      std::vector<std::pair<size_t, Tls::Watched>> changed;
      bool readable = true;
      for (size_t i = 0; i < tls_->watched.size() && readable; ++i) {
        Tls::Watched seen;
        seen.path = tls_->watched[i].path;
        std::error_code ec;
        seen.mtime = std::filesystem::last_write_time(PathFromUtf8(seen.path), ec);
        if (!ec) seen.size = std::filesystem::file_size(PathFromUtf8(seen.path), ec);
        if (!ec) seen.target = std::filesystem::canonical(PathFromUtf8(seen.path), ec);
        if (ec) {
          readable = false;  // a file mid-replacement: look again next time
          break;
        }
        const Tls::Watched& was = tls_->watched[i];
        if (seen.mtime != was.mtime || seen.size != was.size || seen.target != was.target) changed.emplace_back(i, seen);
      }
      if (readable && !changed.empty()) {
        std::string what;
        for (const auto& [index, seen] : changed) what += (what.empty() ? "" : ", ") + seen.path;
        try {
          std::chrono::system_clock::time_point next;
          tls_->context = BuildTlsContext(options_, next);
          tls_->crl_next_update = next;
          ++tls_->generation;
          for (const auto& [index, seen] : changed) tls_->watched[index] = seen;
          reloaded = what;
        } catch (const std::exception& e) {
          // The last one loaded stays in force; tried again at the next look.
          failed = what + ": " + e.what();
        }
      }
    }
    context = tls_->context;
    if (generation) *generation = tls_->generation;
    if (next_update) *next_update = tls_->crl_next_update;
  }
  if (!reloaded.empty()) Log(false, "exchange network: reloaded the TLS files", {{"files", reloaded}});
  if (!failed.empty()) Log(true, "exchange network: reloading the TLS files failed; the ones loaded stay in force", {{"error", failed}});
  return context;
}

void ExchangeNetwork::RecheckPeers() {
  if (!options_.tls || !tls_) return;
  uint64_t generation = 0;
  std::chrono::system_clock::time_point next_update;
  const std::shared_ptr<SSL_CTX> context = TlsContext(&generation, &next_update);
  if (!context) return;
  const auto now = std::chrono::system_clock::now();
  struct Due {
    std::shared_ptr<Conn> conn;
    X509* leaf;
    STACK_OF(X509)* chain;
  };
  std::vector<Due> due;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& c : conns_) {
      if (!c->established || c->closed || c->peer_leaf == nullptr) continue;
      if (c->tls_generation == generation && now < c->verified_until) continue;
      X509_up_ref(c->peer_leaf);
      due.push_back({c, c->peer_leaf, c->peer_chain ? X509_chain_up_ref(c->peer_chain) : nullptr});
    }
  }
  X509_STORE* store = SSL_CTX_get_cert_store(context.get());
  for (auto& d : due) {
    X509_STORE_CTX* check = X509_STORE_CTX_new();
    bool ok = check != nullptr && X509_STORE_CTX_init(check, store, d.leaf, d.chain) == 1;
    int error = X509_V_OK;
    if (ok) {
      // As the handshake checked it: a dialed node's certificate as a server's, an incoming one's as a client's.
      X509_STORE_CTX_set_default(check, d.conn->outgoing ? "ssl_server" : "ssl_client");
      ok = X509_verify_cert(check) == 1;
      error = X509_STORE_CTX_get_error(check);
    }
    if (check) X509_STORE_CTX_free(check);
    ERR_clear_error();
    X509_free(d.leaf);
    if (d.chain) sk_X509_pop_free(d.chain, X509_free);
    if (ok) {
      std::lock_guard<std::mutex> lock(mutex_);
      d.conn->tls_generation = generation;
      d.conn->verified_until = next_update;
      continue;
    }
    const std::string why = error == X509_V_ERR_CERT_REVOKED
                                ? "node " + d.conn->peer_name + "'s certificate has been revoked"
                                : "node " + d.conn->peer_name + "'s certificate no longer verifies: " + X509_verify_cert_error_string(error);
    Log(true, "exchange: a connection's certificate was refused on a new check", {{"node", d.conn->peer_name}, {"why", why}});
    ConnLost(*d.conn, why);
  }
}

bool ExchangeNetwork::TakeUnauthenticated(Conn& conn, const std::string& address) {
  std::lock_guard<std::mutex> lock(unauthenticated_mutex_);
  size_t& from = unauthenticated_by_address_[address];
  if (unauthenticated_ >= options_.max_unauthenticated || from >= options_.max_unauthenticated_per_address) {
    if (from == 0) unauthenticated_by_address_.erase(address);
    return false;
  }
  ++from;
  ++unauthenticated_;
  conn.unauthenticated = true;
  conn.unauthenticated_address = address;
  return true;
}

void ExchangeNetwork::ReleaseUnauthenticated(Conn& conn) {
  std::lock_guard<std::mutex> lock(unauthenticated_mutex_);
  if (!conn.unauthenticated) return;
  conn.unauthenticated = false;
  --unauthenticated_;
  auto it = unauthenticated_by_address_.find(conn.unauthenticated_address);
  if (it != unauthenticated_by_address_.end() && --it->second == 0) unauthenticated_by_address_.erase(it);
}

void ExchangeNetwork::Promote(std::shared_ptr<Conn> conn) {
  if (!WakePipe(conn->wake)) {
    ReleaseUnauthenticated(*conn);
    if (conn->ssl) SSL_free(conn->ssl);
    conn->ssl = nullptr;
    CloseSocket(conn->fd);
    conn->fd = kNoSocket;
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  conns_.push_back(conn);
  conn->thread = std::thread([this, conn] { RunConn(conn); });
}

void ExchangeNetwork::ListenLoop() {
  // Incoming connections in their TLS handshake: no thread of their own until they are through it.
  std::vector<PreAuth> waiting;
  const auto handshake_time = std::min(options_.handshake_timeout, options_.peer_timeout);
  auto drop = [this](PreAuth& w, const std::string& why) {
    ReleaseUnauthenticated(*w.conn);
    if (w.conn->ssl) SSL_free(w.conn->ssl);
    w.conn->ssl = nullptr;
    if (w.conn->fd != kNoSocket) CloseSocket(w.conn->fd);
    w.conn->fd = kNoSocket;
    w.conn->finished = true;
    if (!why.empty()) Log(true, "exchange: an incoming connection was refused", {{"why", why}});
  };
  while (!stopping_) {
    std::vector<pollfd> fds = {PollFor(listen_fd_, POLLIN), PollFor(wake_[0], POLLIN)};
    for (const auto& w : waiting) fds.push_back(PollFor(w.conn->fd, w.events));
    PollSockets(fds.data(), fds.size(), waiting.empty() ? 1000 : 100);
    if (stopping_) break;
    if (fds[1].revents & POLLIN) WakeDrain(wake_[0]);
    // The handshakes under way: a step each where the socket is ready; refused at their deadline.
    {
      const auto now = Clock::now();
      std::vector<PreAuth> still;
      for (size_t i = 0; i < waiting.size(); ++i) {
        PreAuth& w = waiting[i];
        if (fds[2 + i].revents == 0) {
          if (now > w.deadline) {
            drop(w, "no TLS handshake within " + std::to_string(handshake_time.count()) + " ms");
          } else {
            still.push_back(std::move(w));
          }
          continue;
        }
        const int rc = SSL_do_handshake(w.conn->ssl);
        if (rc == 1) {
          // Through the handshake: the peer's certificate verified (the cluster CA, the CRL).
          ReleaseUnauthenticated(*w.conn);
          Promote(w.conn);
          continue;
        }
        const int error = SSL_get_error(w.conn->ssl, rc);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
          w.events = error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
          if (now > w.deadline) drop(w, "no TLS handshake within " + std::to_string(handshake_time.count()) + " ms");
          else still.push_back(std::move(w));
          continue;
        }
        drop(w, "TLS handshake failed: " + LastSslError());
      }
      waiting.swap(still);
    }
    if (fds[0].revents & POLLIN) {
      sockaddr_storage from{};
      socklen_t length = sizeof(from);
      const auto fd = static_cast<SocketHandle>(accept(Native(listen_fd_), reinterpret_cast<sockaddr*>(&from), &length));
      if (fd != kNoSocket) {
        NoInherit(fd);
        auto conn = std::make_shared<Conn>();
        conn->fd = fd;
        if (!TakeUnauthenticated(*conn, AddressText(from))) {
          CloseSocket(fd);
          conn->fd = kNoSocket;
          bool log = false;
          {
            std::lock_guard<std::mutex> s(stats_mutex_);
            ++stats_.refused_unauthenticated;
          }
          {
            std::lock_guard<std::mutex> lock(unauthenticated_mutex_);
            if (Clock::now() - refusal_logged_ > std::chrono::seconds(10)) {
              refusal_logged_ = Clock::now();
              log = true;
            }
          }
          if (log) {
            Log(true, "exchange: incoming connections closed at once: too many are not through their handshake",
                {{"address", AddressText(from)}, {"limit", std::to_string(options_.max_unauthenticated)},
                 {"limit_per_address", std::to_string(options_.max_unauthenticated_per_address)}});
          }
        } else if (options_.tls) {
          const std::shared_ptr<SSL_CTX> context = TlsContext(&conn->tls_generation, &conn->verified_until);
          SetKeepAlive(fd, options_.peer_timeout);
          SetBlocking(fd, false, handshake_time);
          conn->ssl = context ? SSL_new(context.get()) : nullptr;
          PreAuth w{conn, Clock::now() + handshake_time, POLLIN};
          if (conn->ssl == nullptr) {
            drop(w, "no TLS session: " + LastSslError());
          } else {
            SSL_set_fd(conn->ssl, static_cast<int>(fd));  // OpenSSL takes a Windows SOCKET as an int too
            SSL_set_accept_state(conn->ssl);
            waiting.push_back(std::move(w));
          }
        } else {
          // Plaintext (insecure peers): the key proof is the authentication; its place is given back when the
          // handshake ends, either way.
          Promote(conn);
        }
      }
    }
    RecheckPeers();
    // Housekeeping: join finished connections, expire held frames of statements never registered.
    std::vector<std::shared_ptr<Conn>> done;
    uint64_t expired = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto it = conns_.begin(); it != conns_.end();) {
        if ((*it)->finished) {
          done.push_back(*it);
          it = conns_.erase(it);
        } else {
          ++it;
        }
      }
      const auto now = Clock::now();
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (now - it->second->first > options_.pending_ttl) {
          expired += it->second->items.size();
          pending_total_ -= it->second->bytes;
          it = pending_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& c : done)
      if (c->thread.joinable()) c->thread.join();
    if (expired) {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      stats_.rejected += expired;
    }
  }
  for (auto& w : waiting) drop(w, "");
}

std::shared_ptr<ExchangeNetwork::Conn> ExchangeNetwork::OutTo(Peer& peer) {
  if (peer.out && !peer.out->closed) return peer.out;
  auto conn = std::make_shared<Conn>();
  conn->outgoing = true;
  conn->peer_id = peer.id;
  conn->peer_name = peer.name;
  conn->address = peer.address;
  conn->epoch = peer.epoch;
  if (!WakePipe(conn->wake)) throw std::runtime_error("exchange network: no pipe");
  peer.out = conn;
  conns_.push_back(conn);
  conn->thread = std::thread([this, conn] { RunConn(conn); });
  return conn;
}

void ExchangeNetwork::Register(const StatementGrant& grant) {
  std::vector<NodeId> back;
  for (const auto& n : grant.nodes) IdOf(n);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = grants_[grant.statement];
    if (slot) {
      if (slot->secret.size() != grant.secret.size() ||
          CRYPTO_memcmp(slot->secret.data(), grant.secret.data(), grant.secret.size()) != 0)
        throw std::runtime_error("exchange statement " + grant.statement + " is registered here with another credential");
      ++slot->refs;
      return;
    }
    slot = std::make_shared<Grant>();
    slot->statement = grant.statement;
    slot->secret = grant.secret;
    slot->refs = 1;
    for (size_t i = 0; i < grant.nodes.size(); ++i) {
      const NodeId id = ids_.at(grant.nodes[i]);
      slot->tags[id] = HmacSha256(grant.secret, grant.nodes[i]).substr(0, kTagBytes);
      if (id == self_id_) continue;
      auto& peer = peers_[id];
      if (!peer) {
        peer = std::make_unique<Peer>();
        peer->id = id;
        peer->name = grant.nodes[i];
      }
      if (i < grant.endpoints.size() && !grant.endpoints[i].empty() && (!peer->out || peer->out->closed))
        peer->address = grant.endpoints[i];
      if (peer->lost) {
        peer->lost = false;
        back.push_back(id);
      }
      slot->epochs[id] = peer->epoch;
      if (!stopping_ && !peer->address.empty()) OutTo(*peer);
    }
  }
  FrameHandler* handler;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    handler = handler_;
  }
  if (handler)
    for (auto id : back) handler->OnPeerBack(id);
  ReplayPending(grant.statement);
}

void ExchangeNetwork::Unregister(const std::string& statement) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = grants_.find(statement);
  if (it != grants_.end() && --it->second->refs <= 0) grants_.erase(it);
}

bool ExchangeNetwork::Registered(const std::string& statement) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return grants_.count(statement) > 0;
}

void ExchangeNetwork::Send(NodeId to, Frame frame) {
  std::shared_ptr<Conn> conn;
  std::string head;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto g = grants_.find(frame.key.statement);
    auto p = peers_.find(to);
    bool ok = !stopping_ && g != grants_.end() && p != peers_.end() && !p->second->address.empty();
    if (ok) {
      auto e = g->second->epochs.find(to);
      ok = e != g->second->epochs.end() && e->second == p->second->epoch;
    }
    if (!ok) {
      std::lock_guard<std::mutex> s(stats_mutex_);
      ++stats_.dropped;
      return;
    }
    conn = OutTo(*p->second);
    const std::string header = EncodeHeader(frame, g->second->tags.at(self_id_));
    head = Prefix(static_cast<uint32_t>(header.size()), static_cast<uint32_t>(frame.bytes())) + header;
  }
  const uint64_t bytes = frame.bytes();
  {
    std::unique_lock<std::mutex> lock(conn->mu);
    if (bytes > 0 && conn->queued + bytes > options_.send_queue_bytes) {
      const bool room = conn->room.wait_for(lock, options_.peer_timeout, [&] {
        return conn->closed || conn->queued + bytes <= options_.send_queue_bytes || conn->queued == 0;
      });
      if (!room) {
        lock.unlock();
        ConnLost(*conn, "node " + conn->peer_name + " took nothing from its exchange connection for " +
                            std::to_string(options_.peer_timeout.count() / 1000) + " seconds");
        return;
      }
    }
    if (conn->closed) {
      std::lock_guard<std::mutex> s(stats_mutex_);
      ++stats_.dropped;
      return;
    }
    conn->queue.push_back({std::move(head), std::move(frame.payload), bytes});
    conn->queued += bytes;
  }
  conn->Wake();
}

void ExchangeNetwork::ConnLost(Conn& conn, const std::string& why) {
  FrameHandler* handler = nullptr;
  NodeId peer_id = conn.peer_id;
  std::vector<std::shared_ptr<Conn>> close;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (conn.reported) return;
    conn.reported = true;
    conn.Close();
    if (stopping_ || (!conn.established && !conn.outgoing)) return;  // an incoming connection that never said who
    auto p = peers_.find(peer_id);
    if (p == peers_.end()) return;
    Peer& peer = *p->second;
    // Only the peer's current connections speak for it, and only for the epoch they belong to.
    const bool current = (peer.out.get() == &conn || peer.in.get() == &conn) && conn.epoch == peer.epoch;
    if (!current) return;
    ++peer.epoch;
    peer.lost = true;
    for (auto* c : {&peer.out, &peer.in}) {
      if (*c && c->get() != &conn) {
        (*c)->reported = true;
        close.push_back(*c);
      }
      c->reset();
    }
    handler = handler_;
  }
  for (auto& c : close) c->Close();
  {
    std::lock_guard<std::mutex> s(stats_mutex_);
    ++stats_.losses;
  }
  Log(true, "exchange: a node was lost", {{"node", conn.peer_name}, {"why", why}});
  if (handler) handler->OnPeerLost(peer_id, why);
}

// ---------------------------------------------------------------------------------------------------------------
// One connection's thread: dial (outgoing), handshake, then heartbeats, writes and reads until it ends.

namespace {

// Blocking I/O used during the handshake.
bool WriteAllBlocking(SocketHandle fd, SSL* ssl, const std::string& data) {
  size_t at = 0;
  while (at < data.size()) {
    const long n = ssl ? SSL_write(ssl, data.data() + at, static_cast<int>(data.size() - at))
                       : SendSome(fd, data.data() + at, data.size() - at);
    if (n <= 0) return false;
    at += static_cast<size_t>(n);
  }
  return true;
}
bool ReadExactBlocking(SocketHandle fd, SSL* ssl, char* out, size_t size) {
  size_t at = 0;
  while (at < size) {
    const long n = ssl ? SSL_read(ssl, out + at, static_cast<int>(size - at)) : RecvSome(fd, out + at, size - at);
    if (n <= 0) return false;
    at += static_cast<size_t>(n);
  }
  return true;
}
bool ReadWireBlocking(SocketHandle fd, SSL* ssl, std::string& header) {
  char prefix[8];
  if (!ReadExactBlocking(fd, ssl, prefix, 8)) return false;
  uint32_t h, p;
  std::memcpy(&h, prefix, 4);
  std::memcpy(&p, prefix + 4, 4);
  if (h > kMaxHeader || p != 0) return false;
  header.resize(h);
  return ReadExactBlocking(fd, ssl, header.data(), h);
}

// Waits until a non-blocking connect finishes: true when it finished (SO_ERROR then tells how), false on timeout.
bool WaitConnected(SocketHandle fd, std::chrono::milliseconds timeout) {
#ifdef _WIN32
  // select, not WSAPoll: WSAPoll before Windows 10 2004 never reports a refused connect.
  fd_set writable, failed;
  FD_ZERO(&writable);
  FD_ZERO(&failed);
  FD_SET(Native(fd), &writable);
  FD_SET(Native(fd), &failed);
  timeval tv{};
  tv.tv_sec = static_cast<long>(timeout.count() / 1000);
  tv.tv_usec = static_cast<long>((timeout.count() % 1000) * 1000);
  return select(0, nullptr, &writable, &failed, &tv) > 0;
#else
  pollfd pfd = PollFor(fd, POLLOUT);
  return PollSockets(&pfd, 1, static_cast<int>(timeout.count())) == 1;
#endif
}

SocketHandle Dial(const std::string& address, std::chrono::milliseconds timeout, std::string& error) {
  const auto colon = address.rfind(':');
  if (colon == std::string::npos) {
    error = "bad exchange endpoint '" + address + "'";
    return kNoSocket;
  }
  std::string host = address.substr(0, colon);
  if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
  const std::string port = address.substr(colon + 1);
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || !found) {
    error = "can't resolve " + host;
    return kNoSocket;
  }
  SocketHandle result = kNoSocket;
  for (auto* a = found; a && result == kNoSocket; a = a->ai_next) {
    const SocketHandle fd = OpenSocket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd == kNoSocket) continue;
    SetBlocking(fd, false, timeout);
    int rc = connect(Native(fd), a->ai_addr, static_cast<socklen_t>(a->ai_addrlen));
    const int connect_error = rc != 0 ? SocketErrno() : 0;
    if (rc != 0 && WouldBlock(connect_error)) {
      rc = WaitConnected(fd, timeout) ? 0 : -1;
      int so_error = 0;
      socklen_t len = sizeof(so_error);
      if (rc == 0) getsockopt(Native(fd), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &len);
      if (rc != 0 || so_error != 0) {
        error = rc != 0 ? "connect timed out" : SocketErrorText(so_error);
        rc = -1;
      }
    } else if (rc != 0) {
      error = SocketErrorText(connect_error);
    }
    if (rc == 0) result = fd;
    else CloseSocket(fd);
  }
  freeaddrinfo(found);
  return result;
}

}  // namespace

bool ExchangeNetwork::Handshake(Conn& conn, std::string& error) {
  // An incoming connection not yet authenticated (plaintext: until its key proof) gets the short handshake time.
  const auto limit = std::min<std::chrono::milliseconds>(
      options_.peer_timeout, conn.outgoing || options_.tls ? std::chrono::milliseconds(10000) : options_.handshake_timeout);
  SetBlocking(conn.fd, true, limit);
  SetKeepAlive(conn.fd, options_.peer_timeout);
  if (options_.tls && conn.outgoing) {
    const std::shared_ptr<SSL_CTX> context = TlsContext(&conn.tls_generation, &conn.verified_until);
    conn.ssl = context ? SSL_new(context.get()) : nullptr;
    if (conn.ssl == nullptr) {
      error = "no TLS session: " + LastSslError();
      return false;
    }
    SSL_set_fd(conn.ssl, static_cast<int>(conn.fd));  // OpenSSL takes a Windows SOCKET as an int too
    if (SSL_connect(conn.ssl) != 1) {
      error = "TLS handshake failed: " + LastSslError();
      return false;
    }
  } else if (options_.tls && conn.ssl == nullptr) {
    error = "no TLS session";  // an incoming connection is through its TLS handshake before it gets here
    return false;
  }
  std::string nonce(kNonceBytes, '\0');
  RAND_bytes(reinterpret_cast<unsigned char*>(nonce.data()), static_cast<int>(kNonceBytes));
  std::string hello;
  PutU8(hello, kWireHello);
  PutStr16(hello, options_.cluster_id);
  PutStr16(hello, options_.node_name);
  PutStr16(hello, options_.instance_id);
  hello += nonce;
  if (!WriteAllBlocking(conn.fd, conn.ssl, Prefix(static_cast<uint32_t>(hello.size()), 0) + hello)) {
    error = "the peer closed the connection during the handshake";
    return false;
  }
  std::string theirs;
  if (!ReadWireBlocking(conn.fd, conn.ssl, theirs)) {
    error = "the peer sent no hello";
    return false;
  }
  std::string cluster, node, instance, their_nonce;
  try {
    Reader r{theirs};
    if (r.Get<uint8_t>() != kWireHello) throw std::runtime_error("not a hello");
    cluster = r.Str16();
    node = r.Str16();
    instance = r.Str16();
    their_nonce = r.Bytes(kNonceBytes);
  } catch (const std::exception& e) {
    error = std::string("bad hello: ") + e.what();
    return false;
  }
  if (cluster != options_.cluster_id) {
    error = "the peer is in cluster '" + cluster + "', not this one";
    return false;
  }
  if (conn.outgoing && node != conn.peer_name) {
    error = "dialed node " + conn.peer_name + " but node " + node + " answered";
    return false;
  }
  if (options_.tls) {
    std::string cert_cluster, cert_node;
    if (!CertificateNode(conn.ssl, options_.names_only, cert_cluster, cert_node) || cert_node != node ||
        (!options_.names_only && cert_cluster != options_.cluster_id)) {
      error = "the peer's certificate does not name node " + node + " of this cluster";
      return false;
    }
    // Kept to check it again under a later CRL (RecheckPeers).
    conn.peer_leaf = SSL_get1_peer_certificate(conn.ssl);
    if (STACK_OF(X509)* sent = SSL_get_peer_cert_chain(conn.ssl)) conn.peer_chain = X509_chain_up_ref(sent);
  } else {
    // Each side proves it holds the cluster's shared key over this connection: its part (dialer or acceptor),
    // both nodes' names and both nonces. The dialer proves first; the acceptor answers only a proof that holds,
    // so no node computes a proof for a nonce of an unproven party's choosing that another node would accept.
    if (their_nonce == nonce) {
      error = "the peer sent this node's own nonce";
      return false;
    }
    const std::string& dialer = conn.outgoing ? options_.node_name : node;
    const std::string& acceptor = conn.outgoing ? node : options_.node_name;
    const std::string& dialer_nonce = conn.outgoing ? nonce : their_nonce;
    const std::string& acceptor_nonce = conn.outgoing ? their_nonce : nonce;
    auto proof_of = [&](const char* part) {
      return HmacSha256(options_.secret_key, std::string("hc-exchange-proof-2\n") + options_.cluster_id + "\n" + part + "\n" +
                                                 dialer + "\n" + acceptor + "\n" + dialer_nonce + acceptor_nonce);
    };
    auto send_proof = [&](const char* part) {
      std::string proof;
      PutU8(proof, kWireProof);
      proof += proof_of(part);
      return WriteAllBlocking(conn.fd, conn.ssl, Prefix(static_cast<uint32_t>(proof.size()), 0) + proof);
    };
    auto proof_holds = [&](const char* part) {
      std::string got;
      const std::string expected = proof_of(part);
      return ReadWireBlocking(conn.fd, conn.ssl, got) && got.size() == 1 + expected.size() &&
             static_cast<uint8_t>(got[0]) == kWireProof &&
             CRYPTO_memcmp(got.data() + 1, expected.data(), expected.size()) == 0;
    };
    if (conn.outgoing) {
      if (!send_proof("dialer")) {
        error = "the peer closed the connection during the handshake";
        return false;
      }
      if (!proof_holds("acceptor")) {
        error = "the peer did not prove it holds the cluster's key";
        return false;
      }
    } else {
      if (!proof_holds("dialer")) {
        error = "the peer did not prove it holds the cluster's key";
        return false;
      }
      if (!send_proof("acceptor")) {
        error = "the peer closed the connection during the handshake";
        return false;
      }
    }
  }
  if (!conn.outgoing) {
    conn.peer_name = node;
    conn.peer_id = IdOf(node);
  }
  SetBlocking(conn.fd, false, limit);
  // Install as the peer's current connection for its direction.
  std::shared_ptr<Conn> replaced;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& peer = peers_[conn.peer_id];
    if (!peer) {
      peer = std::make_unique<Peer>();
      peer->id = conn.peer_id;
      peer->name = node;
    }
    if (conn.outgoing) {
      if (peer->out.get() != &conn || conn.epoch != peer->epoch) {
        error = "superseded";
        return false;
      }
      conn.established = true;
    } else if (peer->in && !peer->in->closed) {
      // A new incoming connection while an old one is still open: the old one is dead (the peer reconnected).
      replaced = peer->in;
    }
  }
  if (replaced) ConnLost(*replaced, "node " + node + " opened a new exchange connection");
  if (!conn.outgoing) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& peer = peers_[conn.peer_id];
    conn.epoch = peer->epoch;
    for (auto& c : conns_)
      if (c.get() == &conn) peer->in = c;
    conn.established = true;
  }
  {
    std::lock_guard<std::mutex> s(stats_mutex_);
    ++stats_.connections;
  }
  Log(false, "exchange connection up",
      {{"node", node}, {"direction", conn.outgoing ? "out" : "in"}, {"epoch", std::to_string(conn.epoch)}});
  return true;
}

void ExchangeNetwork::RunConn(std::shared_ptr<Conn> self) {
  Conn& conn = *self;
  std::string error;
  bool up = false;
  if (conn.outgoing) {
    // Dial until it works, the connection is dropped, or the node timeout passes.
    const auto deadline = Clock::now() + options_.peer_timeout;
    while (!conn.closed && !stopping_) {
      conn.fd = Dial(conn.address, std::chrono::milliseconds(1000), error);
      if (conn.fd != kNoSocket) break;
      if (Clock::now() > deadline) break;
      pollfd pfd = PollFor(conn.wake[0], POLLIN);
      PollSockets(&pfd, 1, 200);
    }
    if (conn.fd != kNoSocket) up = Handshake(conn, error);
    else if (error.empty()) error = "not dialed";
    if (!up && !conn.closed && error != "superseded")
      // Names the address and the option, so a closed port between the nodes can be seen for what it is.
      ConnLost(conn, "node " + conn.peer_name + " can't be reached on its exchange connection at " + conn.address +
                         " (its cluster_exchange_port: is that port open between the nodes?): " + error);
  } else {
    up = Handshake(conn, error);
    ReleaseUnauthenticated(conn);
    if (!up) {
      Log(true, "exchange: an incoming connection was refused", {{"why", error}});
      ConnLost(conn, error);
    }
  }

  if (up) {
    auto last_rx = Clock::now();
    auto last_tx = Clock::now();
    // Write state: the item being written and how far.
    std::optional<Conn::Out> current;
    size_t head_at = 0, payload_at = 0;
    // Read state.
    char prefix[8];
    size_t prefix_got = 0;
    uint32_t header_len = 0, payload_len = 0;
    std::string header;
    size_t header_got = 0;
    std::shared_ptr<std::string> payload;
    size_t payload_got = 0;
    bool want_write_for_read = false, want_read_for_write = false;
    const auto heartbeat_bytes = [] {
      std::string hb;
      PutU8(hb, kWireHeartbeat);
      return Prefix(static_cast<uint32_t>(hb.size()), 0) + hb;
    }();

    auto io = [&](bool reading, char* buf, size_t n, bool& again, bool& wants_other) -> long {
      again = false;
      wants_other = false;
      if (conn.ssl) {
        const int r = reading ? SSL_read(conn.ssl, buf, static_cast<int>(std::min<size_t>(n, 1 << 30)))
                              : SSL_write(conn.ssl, buf, static_cast<int>(std::min<size_t>(n, 1 << 20)));
        if (r > 0) return r;
        const int e = SSL_get_error(conn.ssl, r);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
          again = true;
          wants_other = reading ? e == SSL_ERROR_WANT_WRITE : e == SSL_ERROR_WANT_READ;
          return 0;
        }
        if (e == SSL_ERROR_ZERO_RETURN) return -2;
        error = "TLS: " + LastSslError();
        return -1;
      }
      const long r = reading ? RecvSome(conn.fd, buf, n) : SendSome(conn.fd, buf, std::min<size_t>(n, 1 << 20));
      if (r > 0) return r;
      if (r == 0 && reading) return -2;
      const int e = SocketErrno();
      if (WouldBlock(e)) {
        again = true;
        return 0;
      }
      error = SocketErrorText(e);
      return -1;
    };

    std::string end;
    while (end.empty()) {
      if (conn.closed || stopping_) break;
      const auto now = Clock::now();
      if (now - last_rx > options_.peer_timeout) {
        end = "node " + conn.peer_name + " has not answered on its exchange connection for " +
              std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now - last_rx).count()) +
              " seconds (it stopped, froze or cannot be reached)";
        break;
      }
      // Writes: queued frames, or a heartbeat when nothing was written for a heartbeat interval.
      bool blocked_write = false;
      while (!blocked_write) {
        if (!current) {
          std::lock_guard<std::mutex> lock(conn.mu);
          if (!conn.queue.empty()) {
            current = std::move(conn.queue.front());
            conn.queue.pop_front();
          } else if (Clock::now() - last_tx >= options_.heartbeat) {
            current = Conn::Out{heartbeat_bytes, nullptr, 0};
            std::lock_guard<std::mutex> s(stats_mutex_);
            ++stats_.heartbeats_sent;
          }
          head_at = payload_at = 0;
        }
        if (!current) break;
        const bool in_head = head_at < current->head.size();
        char* buf = in_head ? current->head.data() + head_at
                            : const_cast<char*>(current->payload->data()) + payload_at;
        const size_t left = in_head ? current->head.size() - head_at : current->payload->size() - payload_at;
        bool again, other;
        const long n = io(false, buf, left, again, other);
        if (n < 0) {
          end = "node " + conn.peer_name + ": the exchange connection broke: " + error;
          break;
        }
        if (again) {
          want_read_for_write = other;
          blocked_write = true;
          break;
        }
        last_tx = Clock::now();
        if (in_head) head_at += static_cast<size_t>(n);
        else payload_at += static_cast<size_t>(n);
        if (head_at == current->head.size() && (!current->payload || payload_at == current->payload->size())) {
          const uint64_t sent = current->data_bytes;
          const bool hb = current->head.size() == heartbeat_bytes.size() && !current->payload;
          current.reset();
          {
            std::lock_guard<std::mutex> lock(conn.mu);
            conn.queued -= sent;
          }
          conn.room.notify_all();
          if (!hb) {
            std::lock_guard<std::mutex> s(stats_mutex_);
            ++stats_.frames_sent;
            stats_.bytes_sent += sent;
          }
        }
      }
      if (!end.empty()) break;
      // Reads, at most a few MiB per turn so writes keep going.
      size_t turn = 0;
      while (turn < (8u << 20)) {
        char* buf;
        size_t want;
        if (prefix_got < 8) {
          buf = prefix + prefix_got;
          want = 8 - prefix_got;
        } else if (header_got < header_len) {
          buf = header.data() + header_got;
          want = header_len - header_got;
        } else {
          buf = payload->data() + payload_got;
          want = payload_len - payload_got;
        }
        bool again, other;
        const long n = io(true, buf, want, again, other);
        if (n == -2) {
          end = "node " + conn.peer_name + " closed its exchange connection";
          break;
        }
        if (n < 0) {
          end = "node " + conn.peer_name + ": the exchange connection broke: " + error;
          break;
        }
        if (again) {
          want_write_for_read = other;
          break;
        }
        turn += static_cast<size_t>(n);
        last_rx = Clock::now();
        if (prefix_got < 8) {
          prefix_got += static_cast<size_t>(n);
          if (prefix_got == 8) {
            std::memcpy(&header_len, prefix, 4);
            std::memcpy(&payload_len, prefix + 4, 4);
            if (header_len == 0 || header_len > kMaxHeader || payload_len > kMaxPayload) {
              end = "node " + conn.peer_name + " sent a malformed exchange frame";
              break;
            }
            header.assign(header_len, '\0');
            header_got = 0;
            payload = std::make_shared<std::string>(payload_len, '\0');
            payload_got = 0;
          }
        } else if (header_got < header_len) {
          header_got += static_cast<size_t>(n);
        } else {
          payload_got += static_cast<size_t>(n);
        }
        if (prefix_got == 8 && header_got == header_len && payload_got == payload_len) {
          prefix_got = 0;
          try {
            Reader r{header};
            const uint8_t kind = r.Get<uint8_t>();
            if (kind == kWireHeartbeat) {
              std::lock_guard<std::mutex> s(stats_mutex_);
              ++stats_.heartbeats_received;
            } else if (kind >= 1 && kind <= 4) {
              Frame f;
              f.kind = static_cast<FrameKind>(kind);
              const std::string tag = r.Bytes(kTagBytes);
              f.key.statement = r.Str16();
              f.key.exchange = r.Get<uint32_t>();
              f.partition = r.Get<uint32_t>();
              f.sequence = r.Get<uint64_t>();
              f.rows = r.Get<uint64_t>();
              f.credit = r.Get<uint64_t>();
              f.attempt = r.Get<uint32_t>();
              f.task = static_cast<int64_t>(r.Get<uint64_t>());
              f.format.layout = r.Get<uint32_t>();
              f.format.duckdb = r.Get<uint64_t>();
              const uint32_t counts = r.Get<uint32_t>();
              if (counts > kMaxHeader) throw std::runtime_error("too many counts");
              for (uint32_t i = 0; i < counts; ++i) {
                PartitionCount c;
                c.partition = r.Get<uint32_t>();
                c.rows = r.Get<uint64_t>();
                c.batches = r.Get<uint64_t>();
                f.counts.push_back(c);
              }
              f.error = r.Str32();
              f.sender = f.kind == FrameKind::kCredit ? self_id_ : conn.peer_id;
              if (f.kind == FrameKind::kData) f.payload = std::move(payload);
              {
                std::lock_guard<std::mutex> s(stats_mutex_);
                ++stats_.frames_received;
                stats_.bytes_received += payload_len;
              }
              const std::string statement = f.key.statement;
              Dispatch(conn, std::move(f), tag, statement);
            } else {
              throw std::runtime_error("unknown frame kind");
            }
          } catch (const std::exception& e) {
            end = "node " + conn.peer_name + " sent a malformed exchange frame: " + e.what();
            break;
          }
          payload.reset();
        }
      }
      if (!end.empty()) break;
      // Wait for the socket, a wake-up (new frames, close) or the next heartbeat.
      bool want_out;
      {
        std::lock_guard<std::mutex> lock(conn.mu);
        want_out = blocked_write || want_write_for_read || (!current && !conn.queue.empty());
      }
      short events = POLLIN;
      if (want_out && !want_read_for_write) events |= POLLOUT;
      if (want_write_for_read) events |= POLLOUT;
      pollfd fds[2] = {PollFor(conn.fd, events), PollFor(conn.wake[0], POLLIN)};
      const int wait_ms = static_cast<int>(std::max<int64_t>(
          1, std::min<int64_t>(options_.heartbeat.count() / 2, 250)));
      // With TLS, decrypted bytes may already be buffered: don't sleep on the socket then.
      if (conn.ssl && SSL_pending(conn.ssl) > 0) continue;
      PollSockets(fds, 2, wait_ms);
      want_write_for_read = want_read_for_write = false;
      if (fds[1].revents & POLLIN) WakeDrain(conn.wake[0]);
    }
    if (!end.empty()) ConnLost(conn, end);
  }

  // Wind down: drop what was queued, wake waiting senders, release the socket.
  {
    std::lock_guard<std::mutex> lock(conn.mu);
    if (!conn.queue.empty()) {
      std::lock_guard<std::mutex> s(stats_mutex_);
      stats_.dropped += conn.queue.size();
    }
    conn.queue.clear();
    conn.queued = 0;
  }
  conn.closed = true;
  conn.room.notify_all();
  if (conn.ssl) {
    SSL_free(conn.ssl);
    conn.ssl = nullptr;
  }
  if (conn.fd != kNoSocket) CloseSocket(conn.fd);
  conn.fd = kNoSocket;
  conn.CloseWake();
  conn.finished = true;
}

bool ExchangeNetwork::Accept(const std::string& from, const Frame& frame, const std::string& tag, std::string& why) {
  // under mutex_
  auto g = grants_.find(frame.key.statement);
  if (g == grants_.end()) return false;
  const NodeId id = ids_.at(from);
  auto t = g->second->tags.find(id);
  if (t == g->second->tags.end()) {
    why = "node " + from + " is not a participant of statement " + frame.key.statement;
    return false;
  }
  if (tag.size() != kTagBytes || CRYPTO_memcmp(tag.data(), t->second.data(), kTagBytes) != 0) {
    why = "node " + from + " sent a frame of statement " + frame.key.statement + " without its credential";
    return false;
  }
  auto e = g->second->epochs.find(id);
  auto p = peers_.find(id);
  if (e == g->second->epochs.end() || p == peers_.end() || e->second != p->second->epoch) {
    why = "stale";
    return false;
  }
  return true;
}

void ExchangeNetwork::Dispatch(Conn& conn, Frame frame, const std::string& tag, const std::string& statement) {
  FrameHandler* handler = nullptr;
  std::string why;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto pit = peers_.find(conn.peer_id);
    if (pit == peers_.end() || conn.epoch != pit->second->epoch) {
      // a connection of an older epoch: everything it still carries is stale
      std::lock_guard<std::mutex> s(stats_mutex_);
      ++stats_.rejected;
      return;
    }
    const bool registered = grants_.count(statement) > 0;
    if (!registered || !handler_) {
      // Not registered here yet (or no handler yet): hold it, bounded.
      const uint64_t bytes = frame.bytes() + 128;
      if (pending_total_ + bytes > options_.pending_bytes) {
        std::lock_guard<std::mutex> s(stats_mutex_);
        ++stats_.rejected;
        why = "too many frames for statements not registered here";
      } else {
        auto& slot = pending_[statement];
        if (!slot) {
          slot = std::make_unique<Pending>();
          slot->first = Clock::now();
        }
        slot->bytes += bytes;
        pending_total_ += bytes;
        slot->items.push_back({conn.peer_id, std::move(frame), tag});
        return;
      }
    } else if (!Accept(conn.peer_name, frame, tag, why)) {
      std::lock_guard<std::mutex> s(stats_mutex_);
      ++stats_.rejected;
    } else {
      handler = handler_;
    }
  }
  if (handler) {
    handler->OnFrame(conn.peer_id, std::move(frame));
    return;
  }
  if (!why.empty() && why != "stale")
    Log(true, "exchange: a frame was refused", {{"node", conn.peer_name}, {"statement", statement}, {"why", why}});
}

void ExchangeNetwork::ReplayPending(const std::string& statement) {
  std::vector<Pending::Item> items;
  FrameHandler* handler;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    handler = handler_;
    auto it = pending_.find(statement);
    if (!handler || it == pending_.end() || !grants_.count(statement)) return;
    pending_total_ -= it->second->bytes;
    std::vector<Pending::Item> all = std::move(it->second->items);
    pending_.erase(it);
    for (auto& item : all) {
      std::string why;
      if (Accept(names_[item.from], item.frame, item.tag, why)) {
        items.push_back(std::move(item));
      } else {
        std::lock_guard<std::mutex> s(stats_mutex_);
        ++stats_.rejected;
      }
    }
  }
  for (auto& item : items) handler->OnFrame(item.from, std::move(item.frame));
}

}  // namespace hardcharger::exchange
