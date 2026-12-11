// The node-to-node transport of the push-based exchange (exchange.hpp's Transport over the network).
//
// Why a framed TCP (+TLS) channel of its own, not Chargewire: Chargewire is HTTP request/response. A long-lived
// result stream carries bytes one way only (the server's response), so credits, aborts and heartbeats going back
// would need a second stream per direction anyway, every frame would pay chunked-encoding and Arrow IPC framing,
// and the server ties every stream to a session and statement (admission, statement logs, per-statement
// cancellation), which is exactly the per-statement cost the exchange must not have. Here a frame is a 46-byte
// header plus the operators' payload, written as is; every exchange of every statement shares the connection.
//
// Shape:
//   - One persistent connection per ORDERED node pair: node A dials B for what A sends to B; B dials A for what B
//     sends to A. Data, finals, credits and aborts flow only from the dialer to the acceptor; heartbeats flow both
//     ways on every connection. No dial races or tie-breaks, frames of one ordered pair are in order by
//     construction (one TCP stream), and each direction encrypts and lands on its own thread.
//   - Mutual TLS with the cluster's node certificates (cluster_ca_cert/cert/key), revoked ones refused
//     (cluster_crl_file, every certificate of the chain): the acceptor and the dialer both check that the peer's
//     certificate names the node it claims (SAN URI hardcharger://<cluster>/<node>, or the subject CN with
//     cluster_identity_source=subject_cn). The files are looked at about once a second and reloaded when they
//     change (a renewed certificate, a new CRL); open connections are checked again under a new CRL, and when a
//     CRL they were checked under passes its nextUpdate. Insecure-peers mode (development): plaintext, the dialer
//     proves it holds the cluster's secret key, then the acceptor does (HMAC over both sides' nonces, both names
//     and each side's part).
//   - An incoming connection holds no thread until it is through its TLS handshake (done on the listener's
//     thread, without blocking); connections not through it are capped in all and per address, and given a
//     short time.
//   - Heartbeats from the connection's own thread every `heartbeat`, independent of query threads: a node that
//     computes is never silent. A connection with no bytes for `peer_timeout` (cluster_node_timeout_seconds) is
//     lost. TCP keepalive (and TCP_USER_TIMEOUT on Linux) is the second line.
//   - A lost connection (either direction, error, EOF, silence, dial failure) reports the peer lost to the handler
//     once and bumps the peer's epoch. A statement records each participant's epoch when it is registered; its
//     frames to or from a peer whose epoch moved since are dropped, so nothing of a statement that saw the loss can
//     be mistaken for new traffic after a reconnect. Statements registered later reconnect and work.
//   - Per-statement authorization: a frame is accepted only for a statement registered on this node (by a stage
//     session the coordinator opened, exchange_stage.hpp), from a node listed as its participant, carrying that
//     node's tag for the statement: HMAC-SHA256(statement secret, node name), 16 bytes. The secret is chosen per
//     statement by the coordinator and travels only inside the stage sessions' tokens. Frames for a statement not
//     registered yet are held (bounded) until it is, and dropped after a while.
//   - Bounded send queue per peer, in bytes. Data is bounded by the operators' credits already; when the queue is
//     full anyway, Send waits for room at most peer_timeout (the peer is then reported lost), so it never blocks a
//     DuckDB thread for good. Control frames never wait.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "exchange.hpp"

struct ssl_ctx_st;

namespace hardcharger::exchange {

// A socket: a file descriptor on POSIX, a SOCKET (an unsigned pointer-sized handle) on Windows. kNoSocket is -1
// on POSIX and INVALID_SOCKET on Windows: both are the all-ones value of the type.
#ifdef _WIN32
using SocketHandle = std::uintptr_t;
#else
using SocketHandle = int;
#endif
inline constexpr SocketHandle kNoSocket = static_cast<SocketHandle>(-1);

struct NetworkOptions {
  std::string cluster_id;
  std::string node_name;
  std::string instance_id;  // this process
  // TLS (node certificates) or plaintext with the shared key.
  bool tls = true;
  std::string ca_cert, cert, key;
  bool names_only = false;  // identity is the certificate's subject CN, not the SAN URI
  std::string crl_file;     // cluster_crl_file: node certificates that are revoked (TLS only)
  std::chrono::milliseconds tls_check_interval{1000};  // how often the TLS files are looked at for a change
  // Incoming connections not through their handshake yet: at most this many in all, and from one address.
  size_t max_unauthenticated = 256;
  size_t max_unauthenticated_per_address = 16;
  std::chrono::milliseconds handshake_timeout{5000};  // for an incoming connection's handshake (at most peer_timeout)
  std::string secret_key;   // insecure mode: proves a peer is a node
  std::string bind_host = "0.0.0.0";
  uint16_t port = 0;           // 0: any free port
  std::string advertise_host;  // what peers dial (the host of cluster_advertise_url)
  std::chrono::milliseconds heartbeat{1000};
  std::chrono::milliseconds peer_timeout{30000};  // cluster_node_timeout_seconds
  uint64_t send_queue_bytes = 256ull << 20;       // per peer
  std::chrono::milliseconds pending_ttl{60000};   // frames of a statement not registered yet
  uint64_t pending_bytes = 64ull << 20;
  std::function<void(bool warning, const std::string& message,
                     const std::vector<std::pair<std::string, std::string>>& fields)> log;
};

// A statement's authorization on this node.
struct StatementGrant {
  std::string statement;
  std::vector<std::string> nodes;      // participants, by name
  std::vector<std::string> endpoints;  // their exchange endpoints (host:port), same order
  std::string secret;                  // raw bytes, the coordinator's per-statement secret
};

struct NetworkStats {
  uint64_t frames_sent = 0, frames_received = 0, bytes_sent = 0, bytes_received = 0;
  uint64_t heartbeats_sent = 0, heartbeats_received = 0;
  uint64_t rejected = 0;  // frames refused: unknown statement expired, wrong tag, not a participant, old epoch
  uint64_t dropped = 0;   // frames not sent: peer lost
  uint64_t connections = 0, losses = 0;
  uint64_t refused_unauthenticated = 0;  // incoming connections closed at once: too many not through their handshake
};

// HMAC-SHA256 (raw bytes).
std::string HmacSha256(const std::string& key, const std::string& data);

// For other mutual-TLS calls between the nodes (the member endpoint's poll, http_client.hpp),
// checked as the exchange checks its peers. The node `ssl`'s peer certificate names (SAN URI
// hardcharger://<cluster>/<node>, or with `names_only` its subject CN): false when none.
bool PeerCertificateNode(struct ssl_st* ssl, bool names_only, std::string& cluster, std::string& node);
// Adds the CRLs of `path` (each issued by a CA of `ca_path`, the newest per issuer, no delta
// CRLs) to `store`; throws when one can't be used. Returns the earliest nextUpdate.
std::chrono::system_clock::time_point LoadPeerCrls(struct x509_store_st* store, const std::string& path,
                                                   const std::string& ca_path);

// Whether a TCP connection to `endpoint` ("host:port", or "[v6]:port") opens within `timeout`
// (POSIX sockets or Winsock).
bool TcpReachable(const std::string& endpoint, std::chrono::milliseconds timeout);

class ExchangeNetwork : public Transport {
 public:
  explicit ExchangeNetwork(NetworkOptions options);
  ~ExchangeNetwork() override;
  ExchangeNetwork(const ExchangeNetwork&) = delete;
  ExchangeNetwork& operator=(const ExchangeNetwork&) = delete;

  // Listens (throws when it can't). Frames that arrive before Attach are held as for unregistered statements.
  void Start();
  void Stop();
  void Attach(FrameHandler* handler);

  // "host:port" peers dial.
  std::string endpoint() const;
  uint16_t port() const { return port_; }

  NodeId self() const override { return self_id_; }
  void Send(NodeId to, Frame frame) override;
  std::string NodeName(NodeId node) const override;
  // The id of a node by name (assigned on first use, stable for the process).
  NodeId IdOf(const std::string& name);

  // Registers a statement (idempotent for the same secret; a different secret is refused). Dials every
  // participant at once, so a node that is gone is reported lost even if nothing is sent to it.
  void Register(const StatementGrant& grant);
  void Unregister(const std::string& statement);
  bool Registered(const std::string& statement) const;

  NetworkStats stats() const;
  const NetworkOptions& options() const { return options_; }

 private:
  struct Conn;
  struct Peer;
  struct Grant;
  struct Pending;
  friend struct Conn;

  struct Tls;
  struct PreAuth;

  void ListenLoop();
  // The TLS context new connections use: the one loaded, or a new one when the files changed since.
  std::shared_ptr<ssl_ctx_st> TlsContext(uint64_t* generation = nullptr,
                                         std::chrono::system_clock::time_point* next_update = nullptr);
  // Under a new CRL (or past the nextUpdate of the one a connection was checked under), every open connection's
  // peer certificate checked again; one that no longer verifies is lost.
  void RecheckPeers();
  // Takes an incoming connection's place among those not through their handshake; false: none left.
  bool TakeUnauthenticated(Conn& conn, const std::string& address);
  void ReleaseUnauthenticated(Conn& conn);
  void Promote(std::shared_ptr<Conn> conn);  // an incoming connection through its TLS handshake gets its thread
  void RunConn(std::shared_ptr<Conn> conn);
  bool Handshake(Conn& conn, std::string& error);
  void Dispatch(Conn& conn, Frame frame, const std::string& tag, const std::string& statement);
  bool Accept(const std::string& from, const Frame& frame, const std::string& tag, std::string& why);
  std::shared_ptr<Conn> OutTo(Peer& peer);  // under mutex_
  void ConnLost(Conn& conn, const std::string& why);
  void ReplayPending(const std::string& statement);
  void Log(bool warning, const std::string& message, std::vector<std::pair<std::string, std::string>> fields);

  NetworkOptions options_;
  NodeId self_id_ = 0;
  uint16_t port_ = 0;
  SocketHandle listen_fd_ = kNoSocket;
  SocketHandle wake_[2] = {kNoSocket, kNoSocket};
  std::unique_ptr<Tls> tls_;
  std::mutex unauthenticated_mutex_;
  std::map<std::string, size_t> unauthenticated_by_address_;
  size_t unauthenticated_ = 0;
  std::chrono::steady_clock::time_point refusal_logged_{};
  std::atomic<bool> stopping_{false};
  std::thread listener_;

  mutable std::mutex mutex_;
  FrameHandler* handler_ = nullptr;
  std::map<std::string, NodeId> ids_;
  std::vector<std::string> names_;
  std::map<NodeId, std::unique_ptr<Peer>> peers_;
  std::map<std::string, std::shared_ptr<Grant>> grants_;
  std::map<std::string, std::unique_ptr<Pending>> pending_;
  uint64_t pending_total_ = 0;
  std::vector<std::shared_ptr<Conn>> conns_;  // every live connection (joined at Stop)

  mutable std::mutex stats_mutex_;
  NetworkStats stats_;
};

}  // namespace hardcharger::exchange
