#include "local_cluster.hpp"

#include <duckdb/common/file_system.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

#include "../client/cluster_cert.hpp"
#include "cluster.hpp"
#include "duckdb_sql.hpp"
#include "logging.hpp"
#include "platform.hpp"
#include "runtime.hpp"
#include "sql_text.hpp"
#include "tokens.hpp"

#if !defined(_WIN32)
extern char** environ;
#endif

namespace hardcharger {

namespace {

namespace fs = std::filesystem;

std::string NodeName(int64_t n) { return "node-" + std::to_string(n); }

// Free 127.0.0.1 ports, all different: each is held until every one is picked.
std::vector<int64_t> FreeLoopbackPorts(std::size_t count, const Config& c) {
  std::vector<int64_t> ports;
  ports.reserve(count);
#ifdef _WIN32
  using Socket = SOCKET;
  const Socket kNone = INVALID_SOCKET;
  auto close_socket = [](Socket s) { closesocket(s); };
#else
  using Socket = int;
  const Socket kNone = -1;
  auto close_socket = [](Socket s) { close(s); };
#endif
  std::vector<Socket> held;
  held.reserve(count + 4);
  while (ports.size() < count) {
    const Socket s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kNone) break;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    socklen_t length = sizeof address;
    if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
        getsockname(s, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
      close_socket(s);
      break;
    }
    held.push_back(s);
    // The coordinator's configured listeners have not bound yet. Keep even a
    // rejected socket open so the OS cannot return it again in this batch.
    const int64_t port = ntohs(address.sin_port);
    if (port == c.port || port == c.health_port || port == c.metrics_port || port == c.cluster_exchange_port) continue;
    ports.push_back(port);
  }
  for (const Socket s : held) close_socket(s);
  if (ports.size() != count) throw std::invalid_argument("local_cluster: no free ports on 127.0.0.1");
  return ports;
}

std::string OwnExecutable() {
#ifdef _WIN32
  std::wstring buffer(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (n == 0 || n >= buffer.size()) return {};
  buffer.resize(n);
  return Utf8NativePath(fs::path(buffer));
#elif defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
  buffer.resize(std::strlen(buffer.c_str()));
  std::error_code ec;
  const fs::path resolved = fs::canonical(buffer, ec);
  return ec ? buffer : Utf8NativePath(resolved);
#else
  std::error_code ec;
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  return ec ? std::string() : Utf8NativePath(exe);
#endif
}

// The directory's lock, held while this process lives: two servers would mint each other's
// certificates away.
std::shared_ptr<void> LockDirectory(const fs::path& directory) {
  const fs::path file = directory / "local-cluster.lock";
#ifdef _WIN32
  HANDLE handle = CreateFileW(file.wstring().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    throw std::invalid_argument("local_cluster: another server uses " + Utf8NativePath(directory) +
                                " (set local_cluster_directory to another directory)");
  }
  return std::shared_ptr<void>(handle, [](void* h) { CloseHandle(h); });
#else
  const int fd = open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) throw std::invalid_argument("local_cluster: can't open " + Utf8NativePath(file) + ": " + std::strerror(errno));
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    throw std::invalid_argument("local_cluster: another server uses " + Utf8NativePath(directory) +
                                " (set local_cluster_directory to another directory)");
  }
  return std::shared_ptr<void>(reinterpret_cast<void*>(static_cast<intptr_t>(fd) + 1),
                               [](void* p) { close(static_cast<int>(reinterpret_cast<intptr_t>(p) - 1)); });
#endif
}

void MakePrivateDirectory(const fs::path& directory) {
  std::error_code ec;
  fs::create_directories(directory, ec);
  if (ec) throw std::invalid_argument("local_cluster: can't create " + Utf8NativePath(directory) + ": " + ec.message());
#ifndef _WIN32
  chmod(directory.c_str(), 0700);
#endif
}

// The cluster id, kept across starts: an access-control store remembers the cluster it
// belongs to.
std::string StableClusterId(const fs::path& directory) {
  const fs::path file = directory / "cluster-id";
  std::ifstream in(file);
  std::string id;
  if (in && std::getline(in, id) && id.size() == 36) return id;
  id = client::RandomClusterId();
  std::ofstream(file, std::ios::trunc) << id << "\n";
  return id;
}

struct SampleScale {
  std::string scale;   // as dbgen takes it
  std::string suffix;  // in the catalog's name
  int files;
};

std::optional<SampleScale> FindScale(const std::string& text) {
  static const std::vector<SampleScale> kScales = {
      {"0.01", "0_01", 2}, {"0.1", "0_1", 4}, {"1", "1", 8}, {"10", "10", 16}};
  std::string wanted = text;
  if (wanted == "1.0") wanted = "1";
  if (wanted == "10.0") wanted = "10";
  for (const auto& s : kScales) {
    if (s.scale == wanted) return s;
  }
  return std::nullopt;
}

std::string AttachSql(const fs::path& sample, const std::string& catalog) {
  return "ATTACH IF NOT EXISTS " + SqlLiteral("ducklake:" + Utf8Path(sample / "lake.ducklake")) + " AS " + catalog +
         " (READ_ONLY, DATA_PATH " + SqlLiteral(Utf8Path(sample / "files") + "/") + ")";
}

const std::vector<std::string>& TpchTables() {
  static const std::vector<std::string> kTables = {"lineitem", "orders", "customer", "part",
                                                   "partsupp", "supplier", "nation",   "region"};
  return kTables;
}

}  // namespace

std::string LocalClusterSampleAttachSql(const fs::path& directory) {
  std::string out;
  std::error_code ec;
  const fs::path samples = directory / "samples";
  if (!fs::is_directory(samples, ec)) return out;
  std::vector<fs::path> done;
  for (const auto& entry : fs::directory_iterator(samples, ec)) {
    if (entry.is_directory(ec) && fs::exists(entry.path() / "DONE", ec)) done.push_back(entry.path());
  }
  std::sort(done.begin(), done.end());
  if (!done.empty()) out += "LOAD ducklake;\n";
  for (const auto& sample : done) out += AttachSql(sample, Utf8NativePath(sample.filename())) + ";\n";
  return out;
}

void PrepareLocalCluster(Loaded& loaded) {
  Config& c = loaded.config;
#if defined(HARDCHARGER_IOS) || defined(__ANDROID__) || defined(HARDCHARGER_EMBEDDED)
  throw std::invalid_argument("local_cluster needs the hardcharger-server program; an embedded server can't start workers");
#endif
  if (c.local_cluster < 2 || c.local_cluster > kLocalClusterMaxNodes) {
    throw std::invalid_argument("local_cluster must be 0 (off) or a number of nodes from 2 to " +
                                std::to_string(kLocalClusterMaxNodes));
  }
  if (c.cluster_enabled && c.cluster_port != 0) {
    throw std::invalid_argument(
        "local_cluster makes this server a cluster of its own on this machine: it can't also join a cluster "
        "(remove cluster_port, or set cluster_enabled: false)");
  }
  const std::string store = c.rbac_store_uri;
  const bool postgres_store = store.starts_with("postgres:") || store.starts_with("postgresql:") ||
                              store.find("host=") != std::string::npos || store.find("dbname=") != std::string::npos;
  if (!store.empty() && !postgres_store) {
    throw std::invalid_argument(
        "local_cluster: the workers can't share a DuckDB-file access-control store (rbac_store_uri), and fragments run "
        "under each node's access control: use a PostgreSQL store, or none");
  }
  auto plan = std::make_shared<LocalClusterPlan>();
  plan->nodes = c.local_cluster;
  plan->executable = OwnExecutable();
  if (plan->executable.empty()) throw std::invalid_argument("local_cluster: can't find this program to start the workers");

  fs::path directory = PathFromUtf8(c.local_cluster_directory);
  if (directory.empty()) {
    if (!c.database.empty() && c.database != ":memory:") {
      const fs::path database = fs::absolute(PathFromUtf8(c.database));
      directory = database.parent_path() / PathFromUtf8(Utf8NativePath(database.stem()) + "-local-cluster");
    } else {
      directory = fs::temp_directory_path() / ("hardcharger-local-cluster-" + std::to_string(c.port));
    }
  }
  directory = fs::absolute(directory);
  MakePrivateDirectory(directory);
  plan->directory = directory;
  plan->lock = LockDirectory(directory);
  plan->cluster_id = StableClusterId(directory);

  // A throwaway CA: new certificates at every start, and the CA's key gone once they are
  // signed (no one can make another node).
  plan->pki = directory / "pki";
  std::error_code ec;
  fs::remove_all(plan->pki, ec);
  MakePrivateDirectory(plan->pki);
  const client::CaFiles ca =
      client::MintClusterCa(plan->cluster_id, "Hardcharger local cluster CA", 30, plan->pki, /*overwrite=*/true);
  plan->ca_cert = Utf8NativePath(ca.cert);
  const std::vector<std::string> dns{"localhost"}, ips{"127.0.0.1"};
  const client::NodeFiles self = client::MintNodeCertificate(plan->cluster_id, plan->coordinator_name, ca.cert, ca.key,
                                                             dns, ips, 30, plan->pki, /*overwrite=*/true);
  // Workers start in their own directories. Resolve a relative spill base
  // once here, before they change directory. An explicit empty setting
  // disables spilling, whereas an omitted setting keeps each node's default.
  const auto temp = c.duckdb.find("temp_directory");
  std::string spill_base;
  if (temp != c.duckdb.end() && !temp->second.empty()) {
    spill_base = duckdb::FileSystem::ExpandPath(temp->second, nullptr);
    if (spill_base.find("://") == std::string::npos) {
      const auto base = fs::absolute(PathFromUtf8(spill_base), ec);
      // DuckDB creates only the last directory on first spill.
      if (!ec) fs::create_directories(base, ec);
      if (ec) throw std::invalid_argument("local_cluster: cannot prepare duckdb.temp_directory");
      spill_base = Utf8Path(base);
    }
    if (!spill_base.ends_with('/')) spill_base += '/';
    temp->second = spill_base + plan->coordinator_name;
  }
  for (int64_t n = 2; n <= plan->nodes; ++n) {
    LocalClusterWorker worker;
    worker.name = NodeName(n);
    worker.directory = directory / worker.name;
    if (temp == c.duckdb.end())
      worker.temp_directory = Utf8Path(worker.directory / "tmp");
    else if (!spill_base.empty())
      worker.temp_directory = spill_base + worker.name;
    MakePrivateDirectory(worker.directory);
    const client::NodeFiles files =
        client::MintNodeCertificate(plan->cluster_id, worker.name, ca.cert, ca.key, dns, ips, 30, plan->pki, true);
    worker.cert = Utf8NativePath(files.cert);
    worker.key = Utf8NativePath(files.key);
    plan->workers.push_back(std::move(worker));
  }
  fs::remove(ca.key, ec);

  // An equal share of this machine for every node.
  int64_t cpus = std::max<int64_t>(1, static_cast<int64_t>(std::thread::hardware_concurrency()));
  if (auto it = c.duckdb.find("threads"); it != c.duckdb.end()) {
    const auto& value = it->second;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), cpus);
    if (parsed.ec != std::errc() || parsed.ptr != value.data() + value.size() || cpus < 1) {
      throw std::invalid_argument("local_cluster requires a positive integer for duckdb.threads");
    }
  }
  plan->threads_per_node = std::max<int64_t>(1, cpus / plan->nodes);
  c.duckdb["threads"] = std::to_string(plan->threads_per_node);
  const int64_t physical = PhysicalMemoryBytes();
  const std::optional<int64_t> total = MemoryLimitBytes(c.memory_limit.empty() ? "80%" : c.memory_limit, physical);
  if (!total || *total <= 0) throw std::invalid_argument("local_cluster: can't read memory_limit");
  plan->memory_per_node_bytes = *total / plan->nodes;
  plan->forwarded_flags = LocalClusterForwardedFlags(c);
  plan->option_variables = LocalClusterOptionVariables();
  plan->instrumentation = c.enable_instrumentation;

  if (c.secret_key.empty()) c.secret_key = RandomSecretKey();
  plan->secret_key = c.secret_key;
  if (postgres_store) plan->store_uri = store;
  c.memory_limit = std::to_string(plan->memory_per_node_bytes) + "B";
  if (c.duckdb.contains("memory_limit")) c.duckdb["memory_limit"] = c.memory_limit;
  for (const auto& [name, value] : c.duckdb) {
    if (name == "memory_limit" || name == "temp_directory") continue;  // passed per node
    std::string variable = "HARDCHARGER_DUCKDB_" + name;
    std::transform(variable.begin(), variable.end(), variable.begin(),
                   [](unsigned char ch) { return std::toupper(ch); });
    plan->duckdb_environment.push_back(variable + "=" + value);
  }
  std::string init;
  if (!c.init_sql_commands.empty()) init += c.init_sql_commands + ";\n";
  init += LocalClusterSampleAttachSql(directory);
  c.init_sql_commands = init;
  // An exchange starts before the other listeners. Letting it bind port
  // zero here could take a slower sibling's planned client or cluster port.
  // Pick the whole set after certificate generation to shorten the interval
  // in which an unrelated process could take a port before the nodes bind.
  const bool exchange = c.cluster_exchange_mode != "object_store";
  const std::size_t per_worker = exchange ? 3 : 2;
  const std::size_t coordinator = 1 + (c.port == 0) + (exchange && c.cluster_exchange_port == 0);
  const auto ports = FreeLoopbackPorts(coordinator + per_worker * plan->workers.size(), c);
  auto next = ports.begin();
  plan->coordinator_cluster_port = *next++;
  if (c.port == 0) c.port = *next++;
  if (exchange && c.cluster_exchange_port == 0) c.cluster_exchange_port = *next++;
  for (auto& worker : plan->workers) {
    worker.cluster_port = *next++;
    worker.client_port = *next++;
    if (exchange) worker.exchange_port = *next++;
  }
  c.cluster_enabled = true;
  c.cluster_id = plan->cluster_id;
  c.cluster_node_name = plan->coordinator_name;
  c.cluster_port = plan->coordinator_cluster_port;
  c.cluster_advertise_url = "https://127.0.0.1:" + std::to_string(plan->coordinator_cluster_port);
  c.cluster_client_url.clear();
  c.cluster_ca_cert = plan->ca_cert;
  c.cluster_cert = Utf8NativePath(self.cert);
  c.cluster_key = Utf8NativePath(self.key);
  c.cluster_crl_file.clear();
  c.cluster_insecure_peers = false;
  c.cluster_identity_source = "san_uri";
  c.cluster_role = "both";
  c.cluster_peers.clear();
  for (const auto& worker : plan->workers) c.cluster_peers.push_back("https://127.0.0.1:" + std::to_string(worker.cluster_port));
  loaded.sources["local_cluster"] = loaded.sources.contains("local_cluster") ? loaded.sources["local_cluster"] : "flag";
  loaded.notes.push_back("local cluster: " + std::to_string(plan->nodes) + " nodes on this machine (this server is " +
                         plan->coordinator_name + "), " + std::to_string(plan->threads_per_node) + " threads and " +
                         std::to_string(plan->memory_per_node_bytes / (1024 * 1024)) + " MiB each, files in " +
                         Utf8NativePath(directory));
  c.local_cluster_plan = std::move(plan);
}

// ---- The workers ----

struct LocalCluster::Process {
  LocalClusterWorker worker;
  int64_t pid = 0;
  std::string state = "stopped";
  int64_t starts = 0;
  bool stop_requested = false;
  std::optional<int64_t> exit_code;
  std::optional<std::chrono::system_clock::time_point> started_at;
#ifdef _WIN32
  HANDLE process = nullptr;
  HANDLE stdin_write = nullptr;
#else
  int stdin_write = -1;
#endif
};

namespace {

#ifdef _WIN32
std::wstring Wide(const std::string& text) {
  if (text.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring out(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
  return out;
}

// One argument as CommandLineToArgvW reads it back.
std::wstring QuoteArgument(const std::wstring& argument) {
  if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) return argument;
  std::wstring out = L"\"";
  for (auto it = argument.begin();; ++it) {
    std::size_t backslashes = 0;
    while (it != argument.end() && *it == L'\\') {
      ++it;
      ++backslashes;
    }
    if (it == argument.end()) {
      out.append(backslashes * 2, L'\\');
      break;
    }
    if (*it == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
    } else {
      out.append(backslashes, L'\\');
    }
    out.push_back(*it);
  }
  out.push_back(L'"');
  return out;
}
#endif

// What a worker's environment keeps of this one: everything but the server's own options
// (HARDCHARGER_<option>, HARDCHARGER_CONFIG...), which would make it another copy of this
// server (its database, its listener, another local cluster).
bool KeepVariable(const std::string& entry, const std::vector<std::string>& dropped) {
  const auto eq = entry.find('=');
  std::string name = entry.substr(0, eq);
#ifdef _WIN32
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::toupper(ch); });
#endif
  return !name.starts_with("HARDCHARGER_DUCKDB_") && std::find(dropped.begin(), dropped.end(), name) == dropped.end();
}

}  // namespace

LocalCluster::LocalCluster(std::shared_ptr<const LocalClusterPlan> plan)
    : plan_(std::move(plan)), started_at_(std::chrono::system_clock::now()) {
  for (const auto& worker : plan_->workers) {
    auto process = std::make_unique<Process>();
    process->worker = worker;
    processes_.push_back(std::move(process));
  }
#ifdef _WIN32
  // Every worker is in this job, which goes with this process: Windows ends them when it
  // exits in any way.
  job_ = CreateJobObjectW(nullptr, nullptr);
  if (job_ != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(static_cast<HANDLE>(job_), JobObjectExtendedLimitInformation, &limits, sizeof limits);
  }
#endif
}

LocalCluster::~LocalCluster() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  if (watcher_.joinable()) watcher_.join();
  StopAll();
#ifdef _WIN32
  if (job_ != nullptr) CloseHandle(static_cast<HANDLE>(job_));
#endif
}

void LocalCluster::StartAll() {
  {
    std::lock_guard lock(mutex_);
    for (auto& process : processes_) Spawn(*process);
  }
  watcher_ = std::thread([this] { Watch(); });
}

void LocalCluster::Watch() {
  while (true) {
    {
      std::lock_guard lock(mutex_);
      if (stopping_) return;
      Reap();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
}

void LocalCluster::Spawn(Process& process) {
  const LocalClusterWorker& w = process.worker;
  const LocalClusterPlan& p = *plan_;
  std::vector<std::string> peers;
  peers.push_back("https://127.0.0.1:" + std::to_string(p.coordinator_cluster_port));
  for (const auto& other : p.workers) {
    if (other.name != w.name) peers.push_back("https://127.0.0.1:" + std::to_string(other.cluster_port));
  }
  std::string peer_list;
  for (const auto& peer : peers) peer_list += (peer_list.empty() ? "" : ",") + peer;
  const std::string init = LocalClusterSampleAttachSql(p.directory);
  std::vector<std::string> args = {
      p.executable, "--local-cluster=0", "--host=127.0.0.1", "--port=" + std::to_string(w.client_port),
      "--database=:memory:", "--web-ui=false", "--health-port=0", "--metrics-port=0", "--no-banner",
      "--log-emoji=never", "--stop-on-stdin-close=true", "--graceful-shutdown=false",
      "--memory-limit=" + std::to_string(p.memory_per_node_bytes) + "B", "--init-sql-commands=" + init,
      "--cluster-enabled=true", "--cluster-id=" + p.cluster_id, "--cluster-node-name=" + w.name,
      "--cluster-port=" + std::to_string(w.cluster_port),
      "--cluster-exchange-port=" + std::to_string(w.exchange_port),
      "--cluster-advertise-url=https://127.0.0.1:" + std::to_string(w.cluster_port), "--cluster-ca-cert=" + p.ca_cert,
      "--cluster-cert=" + w.cert, "--cluster-key=" + w.key, "--cluster-peers=" + peer_list, "--cluster-role=worker",
      // The other nodes' keys are in the same directory: no statement on this node reads them.
      "--sensitive-paths=" + Utf8NativePath(p.pki)};
  for (const auto& flag : p.forwarded_flags) args.push_back(flag);
  // Instrumentation as on this server, each worker in its own file (not this server's catalog:
  // its init SQL, which attaches one, does not run on the workers).
  args.push_back(std::string("--enable-instrumentation=") + (p.instrumentation ? "true" : "false"));
  if (p.instrumentation) {
    args.push_back("--instrumentation-db-path=" + Utf8NativePath(w.directory / "hardcharger_instrumentation.db"));
  }

  const std::vector<std::string>& dropped = p.option_variables;
  auto environment = p.duckdb_environment;
  environment.push_back("HARDCHARGER_DUCKDB_TEMP_DIRECTORY=" + w.temp_directory);
  // Secrets in the environment, never on a command line: the key every node shares, and an
  // administrator password nobody needs (nodes sign in to each other with certificates).
  environment.push_back("HARDCHARGER_SECRET_KEY=" + p.secret_key);
  environment.push_back("HARDCHARGER_ADMIN_PASSWORD=" + RandomSecretKey());
  if (!p.store_uri.empty()) environment.push_back("HARDCHARGER_RBAC_STORE_URI=" + p.store_uri);
  const fs::path log = w.directory / "server.log";
  std::error_code ec;
  fs::create_directories(w.directory / "tmp", ec);

#ifdef _WIN32
  if (wchar_t* block = GetEnvironmentStringsW()) {
    for (const wchar_t* entry = block; *entry; entry += wcslen(entry) + 1) {
      const std::wstring wide(entry);
      const int n =
          WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
      std::string text(static_cast<std::size_t>(n), '\0');
      WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), text.data(), n, nullptr, nullptr);
      if (!text.empty() && text[0] != '=' && KeepVariable(text, dropped)) environment.push_back(text);
    }
    FreeEnvironmentStringsW(block);
  }
  std::sort(environment.begin(), environment.end(), [](const std::string& a, const std::string& b) {
    return _stricmp(a.c_str(), b.c_str()) < 0;
  });
  std::wstring env_block;
  for (const auto& entry : environment) env_block += Wide(entry) + L'\0';
  env_block += L'\0';
  std::wstring command_line;
  for (const auto& arg : args) command_line += (command_line.empty() ? L"" : L" ") + QuoteArgument(Wide(arg));

  SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE read_end = nullptr, write_end = nullptr;
  if (!CreatePipe(&read_end, &write_end, &inherit, 0)) throw std::runtime_error("local cluster: can't make a pipe");
  SetHandleInformation(write_end, HANDLE_FLAG_INHERIT, 0);
  HANDLE log_handle = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (log_handle == INVALID_HANDLE_VALUE) {
    CloseHandle(read_end);
    CloseHandle(write_end);
    throw std::runtime_error("local cluster: can't write " + Utf8NativePath(log));
  }
  // Only these two handles reach the worker.
  HANDLE inherited[2] = {read_end, log_handle};
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<char> attributes(size);
  auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
  InitializeProcThreadAttributeList(list, 1, 0, &size);
  UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof inherited, nullptr, nullptr);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof startup;
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = read_end;
  startup.StartupInfo.hStdOutput = log_handle;
  startup.StartupInfo.hStdError = log_handle;
  startup.lpAttributeList = list;
  PROCESS_INFORMATION info{};
  const std::wstring exe = Wide(p.executable);
  const std::wstring cwd = w.directory.wstring();
  const BOOL ok = CreateProcessW(exe.c_str(), command_line.data(), nullptr, nullptr, TRUE,
                                 EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                     CREATE_NEW_PROCESS_GROUP,
                                 env_block.data(), cwd.c_str(), &startup.StartupInfo, &info);
  const DWORD error = GetLastError();
  DeleteProcThreadAttributeList(list);
  CloseHandle(read_end);
  CloseHandle(log_handle);
  if (!ok) {
    CloseHandle(write_end);
    throw std::runtime_error("local cluster: can't start " + w.name + " (error " + std::to_string(error) + ")");
  }
  if (job_ != nullptr) AssignProcessToJobObject(static_cast<HANDLE>(job_), info.hProcess);
  CloseHandle(info.hThread);
  process.process = info.hProcess;
  process.stdin_write = write_end;
  process.pid = static_cast<int64_t>(info.dwProcessId);
#else
  for (char** entry = environ; entry && *entry; ++entry) {
    const std::string text(*entry);
    if (KeepVariable(text, dropped)) environment.push_back(text);
  }
  // Everything the child needs is built before the fork: between fork and exec, with this
  // server's threads running, nothing may allocate.
  std::vector<char*> argv, envp;
  for (auto& arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  for (auto& entry : environment) envp.push_back(entry.data());
  envp.push_back(nullptr);
  int fds[2];
  if (pipe(fds) != 0) throw std::runtime_error("local cluster: can't make a pipe");
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  const int log_fd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (log_fd < 0) {
    close(fds[0]);
    close(fds[1]);
    throw std::runtime_error("local cluster: can't write " + Utf8NativePath(log));
  }
  const std::string cwd = Utf8NativePath(w.directory);
  rlimit files{};
  const int max_fd = getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur != RLIM_INFINITY
                         ? static_cast<int>(std::min<rlim_t>(files.rlim_cur, 1 << 20))
                         : 65536;
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    close(log_fd);
    throw std::runtime_error("local cluster: can't start " + w.name + ": fork failed");
  }
  if (pid == 0) {
    dup2(fds[0], STDIN_FILENO);
    dup2(log_fd, STDOUT_FILENO);
    dup2(log_fd, STDERR_FILENO);
    // Nothing else of this server reaches the worker (its listeners, its files).
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, 3U, ~0U, 0U) != 0)
#endif
      for (int fd = 3; fd < max_fd; ++fd) close(fd);
    // Its own process group: a terminal's Ctrl-C reaches this server, which stops it.
    setpgid(0, 0);
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    signal(SIGPIPE, SIG_DFL);
    if (chdir(cwd.c_str()) != 0) _exit(126);
    execve(argv[0], argv.data(), envp.data());
    const char* message = "local cluster: could not start the server\n";
    (void)!write(STDERR_FILENO, message, std::strlen(message));
    _exit(127);
  }
  close(fds[0]);
  close(log_fd);
  process.stdin_write = fds[1];
  process.pid = pid;
#endif
  process.starts += 1;
  process.state = "running";
  process.stop_requested = false;
  process.exit_code.reset();
  process.started_at = std::chrono::system_clock::now();
  Log(LogLevel::kInfo, "local cluster: started a worker",
      {{"node", w.name}, {"pid", std::to_string(process.pid)}, {"client_port", std::to_string(w.client_port)},
       {"cluster_port", std::to_string(w.cluster_port)}, {"log", Utf8NativePath(log)}});
}

void LocalCluster::Reap() {
  for (auto& process_ptr : processes_) {
    Process& process = *process_ptr;
    if (process.pid == 0) continue;
    std::optional<int64_t> code;
#ifdef _WIN32
    if (WaitForSingleObject(process.process, 0) == WAIT_OBJECT_0) {
      DWORD exit = 0;
      GetExitCodeProcess(process.process, &exit);
      code = static_cast<int64_t>(exit);
      CloseHandle(process.process);
      process.process = nullptr;
      if (process.stdin_write != nullptr) CloseHandle(process.stdin_write);
      process.stdin_write = nullptr;
    }
#else
    int status = 0;
    if (waitpid(static_cast<pid_t>(process.pid), &status, WNOHANG) == static_cast<pid_t>(process.pid)) {
      code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
      if (process.stdin_write >= 0) close(process.stdin_write);
      process.stdin_write = -1;
    }
#endif
    if (!code) continue;
    process.exit_code = code;
    process.state = process.stop_requested ? "stopped" : "exited";
    Log(process.stop_requested ? LogLevel::kInfo : LogLevel::kWarning,
        process.stop_requested ? "local cluster: a worker stopped" : "local cluster: a worker exited on its own",
        {{"node", process.worker.name}, {"pid", std::to_string(process.pid)}, {"exit_code", std::to_string(*code)},
         {"log", Utf8NativePath(process.worker.directory / "server.log")}});
    process.pid = 0;
  }
}

LocalClusterNodeState LocalCluster::StateOf(const Process& process) const {
  LocalClusterNodeState state;
  state.name = process.worker.name;
  state.role = "worker";
  state.state = process.state;
  state.pid = process.pid;
  state.client_port = process.worker.client_port;
  state.cluster_port = process.worker.cluster_port;
  state.restarts = std::max<int64_t>(0, process.starts - 1);
  state.exit_code = process.exit_code;
  state.started_at = process.started_at;
  state.log_file = Utf8NativePath(process.worker.directory / "server.log");
  return state;
}

std::vector<LocalClusterNodeState> LocalCluster::Nodes() const {
  std::vector<LocalClusterNodeState> out;
  LocalClusterNodeState self;
  self.name = plan_->coordinator_name;
  self.role = "coordinator";
  self.state = "running";
#ifdef _WIN32
  self.pid = static_cast<int64_t>(GetCurrentProcessId());
#else
  self.pid = static_cast<int64_t>(getpid());
#endif
  self.cluster_port = plan_->coordinator_cluster_port;
  self.started_at = started_at_;
  out.push_back(self);
  std::lock_guard lock(mutex_);
  for (const auto& process : processes_) out.push_back(StateOf(*process));
  return out;
}

LocalClusterNodeState LocalCluster::Stop(const std::string& name, bool kill) {
  std::unique_lock lock(mutex_);
  Reap();
  auto it = std::find_if(processes_.begin(), processes_.end(), [&](const auto& p) { return p->worker.name == name; });
  if (it == processes_.end()) {
    throw std::invalid_argument("no worker '" + name + "' in this local cluster" +
                                (name == plan_->coordinator_name ? " (it is this server)" : ""));
  }
  Process& process = **it;
  if (process.pid == 0) return StateOf(process);
  process.stop_requested = true;
  process.state = "stopping";
#ifdef _WIN32
  if (kill) TerminateProcess(process.process, 1);
  if (process.stdin_write != nullptr) CloseHandle(process.stdin_write);
  process.stdin_write = nullptr;
#else
  if (kill) ::kill(static_cast<pid_t>(process.pid), SIGKILL);
  if (process.stdin_write >= 0) close(process.stdin_write);  // the worker stops on its stdin's end
  process.stdin_write = -1;
#endif
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (process.pid != 0) {
    Reap();
    if (process.pid == 0) break;
    if (std::chrono::steady_clock::now() > deadline) {
#ifdef _WIN32
      TerminateProcess(process.process, 1);
#else
      ::kill(static_cast<pid_t>(process.pid), SIGKILL);
#endif
    }
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    lock.lock();
  }
  return StateOf(process);
}

LocalClusterNodeState LocalCluster::Start(const std::string& name) {
  std::lock_guard lock(mutex_);
  Reap();
  auto it = std::find_if(processes_.begin(), processes_.end(), [&](const auto& p) { return p->worker.name == name; });
  if (it == processes_.end()) {
    throw std::invalid_argument("no worker '" + name + "' in this local cluster" +
                                (name == plan_->coordinator_name ? " (it is this server)" : ""));
  }
  // Already running: nothing to do (a statement may be bound more than once).
  if ((*it)->pid == 0) Spawn(**it);
  return StateOf(**it);
}

void LocalCluster::StopAll(std::chrono::milliseconds wait) {
  std::unique_lock lock(mutex_);
  for (auto& process : processes_) {
    if (process->pid == 0) continue;
    process->stop_requested = true;
    process->state = "stopping";
#ifdef _WIN32
    if (process->stdin_write != nullptr) CloseHandle(process->stdin_write);
    process->stdin_write = nullptr;
#else
    if (process->stdin_write >= 0) close(process->stdin_write);
    process->stdin_write = -1;
#endif
  }
  const auto deadline = std::chrono::steady_clock::now() + wait;
  bool killed = false;
  while (true) {
    Reap();
    const bool any = std::any_of(processes_.begin(), processes_.end(), [](const auto& p) { return p->pid != 0; });
    if (!any) break;
    if (!killed && std::chrono::steady_clock::now() > deadline) {
      killed = true;
      for (auto& process : processes_) {
        if (process->pid == 0) continue;
#ifdef _WIN32
        TerminateProcess(process->process, 1);
#else
        ::kill(static_cast<pid_t>(process->pid), SIGKILL);
#endif
      }
    }
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    lock.lock();
  }
}

// ---- The sample lake ----

std::vector<LocalClusterSampleTable> LocalCluster::CreateSample(Runtime& runtime, const std::string& scale_text) {
  const auto scale = FindScale(scale_text);
  if (!scale) throw std::invalid_argument("hardcharger_local_cluster_sample(): the scale factor must be 0.01, 0.1, 1 or 10");
  if (runtime.engine_instance == nullptr) throw std::runtime_error("the engine is not running");
  std::lock_guard sample_lock(sample_mutex_);
  const std::string catalog = "tpch_sf" + scale->suffix;
  const fs::path sample = plan_->directory / "samples" / catalog;
  const fs::path done = sample / "DONE";
  std::error_code ec;
  if (!fs::exists(done, ec)) {
    fs::remove_all(sample, ec);
    MakePrivateDirectory(sample / "files");
    Log(LogLevel::kInfo, "local cluster: writing the TPC-H sample", {{"catalog", catalog}, {"scale", scale->scale}});
    chargewire_duckdb::Connection connection;
    chargewire_duckdb::Call(
        [&](auto* err) { return duckdb_v2_connection_create(runtime.engine_instance, connection.out(), err); });
    auto* c = connection.get();
    const std::string gen = "__hc_sample_gen", lake = "__hc_sample_lake";
    auto cleanup = [&] {
      for (const auto& name : {gen, lake}) {
        try {
          chargewire_duckdb::RunSql(c, "DETACH DATABASE IF EXISTS " + name);
        } catch (const std::exception&) {
        }
      }
    };
    try {
      chargewire_duckdb::RunSql(c, "INSTALL tpch; LOAD tpch; INSTALL ducklake; LOAD ducklake");
      cleanup();
      chargewire_duckdb::RunSql(c, "ATTACH ':memory:' AS " + gen);
      chargewire_duckdb::RunSql(c, "ATTACH " + SqlLiteral("ducklake:" + Utf8Path(sample / "lake.ducklake")) +
                                       " AS " + lake + " (DATA_PATH " +
                                       SqlLiteral(Utf8Path(sample / "files") + "/") + ")");
      // One dbgen step per file: each step is a slice of every table (lineitem and orders by
      // key range), so every table has `files` files for the nodes to share out.
      for (int step = 0; step < scale->files; ++step) {
        chargewire_duckdb::RunSql(c, "CALL dbgen(sf = " + scale->scale + ", catalog = '" + gen + "', children = " +
                                         std::to_string(scale->files) + ", step = " + std::to_string(step) + ")");
        for (const auto& table : TpchTables()) {
          chargewire_duckdb::RunSql(c, step == 0 ? "CREATE TABLE " + lake + ".main." + table + " AS SELECT * FROM " + gen +
                                                       ".main." + table
                                                 : "INSERT INTO " + lake + ".main." + table + " SELECT * FROM " + gen +
                                                       ".main." + table);
          chargewire_duckdb::RunSql(c, "DROP TABLE " + gen + ".main." + table);
        }
      }
      std::ostringstream summary;
      for (const auto& table : TpchTables()) {
        const std::string rows = chargewire_duckdb::QueryText(c, "SELECT count(*) FROM " + lake + ".main." + table);
        const std::string files =
            chargewire_duckdb::QueryText(c, "SELECT count(*) FROM ducklake_list_files('" + lake + "', '" + table + "')");
        summary << table << " " << rows << " " << files << "\n";
      }
      cleanup();
      std::ofstream(done, std::ios::trunc) << summary.str();
    } catch (...) {
      cleanup();
      fs::remove_all(sample, ec);
      throw;
    }
  }
  std::vector<LocalClusterSampleTable> out;
  {
    std::ifstream in(done);
    LocalClusterSampleTable row;
    while (in >> row.table >> row.rows >> row.files) out.push_back(row);
  }
  // Every live node attaches it (this one too, over its own cluster port); a worker started
  // later attaches it at its start.
  if (runtime.cluster != nullptr) {
    std::string failed;
    for (const std::string& sql : {std::string("LOAD ducklake"), AttachSql(sample, catalog)}) {
      for (const auto& answer : runtime.cluster->Ask(sql, true, std::chrono::minutes(2))) {
        if (!answer.error.empty()) failed += (failed.empty() ? "" : "; ") + answer.node_name + ": " + answer.error;
      }
      if (!failed.empty()) break;
    }
    if (!failed.empty()) throw std::runtime_error("the sample " + catalog + " is written, but not every node attached it: " + failed);
  }
  return out;
}

}  // namespace hardcharger
