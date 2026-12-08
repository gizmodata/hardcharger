// Sends Ranger audit events, the access decisions Ranger's policies made, to Ranger's audit
// store (Solr or Elasticsearch), as Ranger's own plugins do: Ranger Admin's Audit > Access tab
// then lists this server's decisions with the deciding policy.
//
// Nothing here may slow or fail a statement. Submit() only queues (a short lock; when the queue
// is full the event is dropped and counted). A sender thread posts batches every
// flush_interval, or sooner when batch_size are queued. A batch the destination does not take
// is spooled to disk (when spool_dir is set, up to spool_max_bytes; past that, dropped and
// counted) and sent again, oldest first, once the destination takes a batch. Each document has
// a unique id, so a batch sent twice (an answer lost after the store took it) is stored once.
// Outages are logged: the first failure, then at most every 30 s, and the return.
//
// The native audit log (audit.hpp) is unaffected: it records every statement as before.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "authz/ranger/audit_event.hpp"
#include "http_client.hpp"
#include "thread_annotations.hpp"

namespace hardcharger::authz::ranger {

enum class AuditDestination { kSolr, kElasticsearch };

struct AuditSinkOptions {
  // Solr: the audit collection's URL (https://solr.example.com:8983/solr/ranger_audits); documents are posted
  // to <url>/update. Elasticsearch: the audit index's URL (https://es.example.com:9200/ranger_audits); posted
  // to <url>/_bulk.
  std::string url;
  AuditDestination destination = AuditDestination::kSolr;
  std::string username;  // Basic auth; empty: none
  std::string password;
  HttpTlsOptions tls;
  std::chrono::milliseconds timeout = std::chrono::seconds(10);
  size_t batch_size = 500;
  std::chrono::milliseconds flush_interval = std::chrono::seconds(1);  // 0: no thread (tests)
  size_t queue_capacity = 100000;
  std::filesystem::path spool_dir;  // empty: a batch not taken is dropped
  uint64_t spool_max_bytes = 256ull * 1024 * 1024;
  // What each document says of where it comes from.
  std::string service_name;  // repo: the Ranger service
  std::string cluster_name;
  std::string agent_host;
};

// One HTTP POST, as the sink makes it: HttpPost in the server, a fake in tests.
using Poster = std::function<HttpResponse(const std::string& url, const std::string& body,
                                          const std::string& content_type, const HttpRequestOptions& options)>;

struct AuditStats {
  uint64_t sent = 0;     // documents the destination took
  uint64_t dropped = 0;  // documents lost: queue full, spool full or unset, after Stop
  uint64_t spooled = 0;  // documents written to the spool (sent later, or dropped)
  uint64_t post_failures = 0;
  size_t queued = 0;
  uint64_t spool_bytes = 0;
};

class RangerAuditSink {
 public:
  // Starts the sender. Throws std::invalid_argument for options it cannot use.
  static std::unique_ptr<RangerAuditSink> Start(AuditSinkOptions options, Poster poster = nullptr);
  ~RangerAuditSink();
  RangerAuditSink(const RangerAuditSink&) = delete;
  RangerAuditSink& operator=(const RangerAuditSink&) = delete;

  // Queues an event; never waits on the destination.
  void Submit(AuditEvent event);
  // Sends what is queued now (and the spool first, when the destination takes it), on the
  // calling thread; true when everything was taken. The sender calls it; tests call it directly
  // with flush_interval 0.
  bool Flush();
  // Sends what is queued (one try; what is not taken is spooled), stops the sender. Idempotent;
  // the destructor calls it. Events submitted afterwards are dropped.
  void Stop();

  AuditStats stats() const;

  // The document an event is stored as (JSON), with `id` and `seq_num`, the fields of Ranger's
  // audit schema (ranger_audits).
  static std::string Document(const AuditEvent& event, const AuditSinkOptions& options, const std::string& id,
                              uint64_t seq_num);
  static std::filesystem::path SpoolFile(const std::filesystem::path& dir, const std::string& service);

 private:
  RangerAuditSink(AuditSinkOptions options, Poster poster);

  void SendLoop();
  // Posts documents (one batch); true when the destination took every one.
  bool Post(const std::vector<std::string>& documents, std::string& error);
  // Sends the spool, oldest first; true when it is empty afterwards.
  bool SendSpool(std::string& error) HC_REQUIRES(send_mutex_);
  void Spool(const std::vector<std::string>& documents) HC_REQUIRES(send_mutex_);
  void NoteAnswer(bool answered, const std::string& error) HC_REQUIRES(send_mutex_);

  const AuditSinkOptions options_;
  const Poster poster_;
  HttpRequestOptions request_options_;
  std::string post_url_;
  std::string id_prefix_;  // random per process: ids stay unique across restarts

  mutable Mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<AuditEvent> queue_ HC_GUARDED_BY(queue_mutex_);
  bool stopping_ HC_GUARDED_BY(queue_mutex_) = false;
  bool stopped_ HC_GUARDED_BY(queue_mutex_) = false;

  // One sender at a time (the thread, Flush from Stop or a test).
  Mutex send_mutex_;
  uint64_t seq_num_ HC_GUARDED_BY(send_mutex_) = 0;
  bool up_ HC_GUARDED_BY(send_mutex_) = true;
  int64_t outage_logged_ms_ HC_GUARDED_BY(send_mutex_) = 0;
  std::atomic<uint64_t> spool_bytes_{0};

  std::atomic<uint64_t> sent_{0};
  std::atomic<uint64_t> dropped_{0};
  std::atomic<uint64_t> spooled_{0};
  std::atomic<uint64_t> post_failures_{0};

  std::mutex stop_mutex_;
  std::thread sender_;
};

}  // namespace hardcharger::authz::ranger
