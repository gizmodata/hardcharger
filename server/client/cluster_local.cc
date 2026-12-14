#include "cluster_local.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "cluster_cert.hpp"
#include "options.hpp"

namespace hardcharger::client {

namespace {

namespace fs = std::filesystem;

std::string RandomHex(std::size_t bytes) {
  std::vector<unsigned char> buffer(bytes);
  if (RAND_bytes(buffer.data(), static_cast<int>(bytes)) != 1) throw std::runtime_error("no random bytes");
  static const char* kHex = "0123456789abcdef";
  std::string out;
  for (const unsigned char b : buffer) {
    out += kHex[b >> 4];
    out += kHex[b & 0x0F];
  }
  return out;
}

// A password people can type: letters and digits, none of the separators a URL, a shell
// or a Basic-auth header would cut it on.
std::string RandomPassword() {
  static const char* kAlphabet = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  const std::size_t n = std::strlen(kAlphabet);
  std::vector<unsigned char> buffer(20);
  if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) throw std::runtime_error("no random bytes");
  std::string out;
  for (const unsigned char b : buffer) out += kAlphabet[b % n];
  return out;
}

std::string YamlQuoted(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out + "\"";
}

std::string NodeName(int n) { return "node-" + std::to_string(n); }

bool IsIpAddress(const std::string& text) {
#ifdef _WIN32
  return text.find_first_not_of("0123456789.") == std::string::npos || text.find(':') != std::string::npos;
#else
  unsigned char buffer[16];
  return inet_pton(AF_INET, text.c_str(), buffer) == 1 || inet_pton(AF_INET6, text.c_str(), buffer) == 1;
#endif
}

bool IsLoopback(const std::string& host) {
  return host == "localhost" || host == "127.0.0.1" || host == "::1" || host.starts_with("127.");
}

void Usage(std::ostream& out) {
  out << "Usage: hardcharger cluster init --dir DIR [--nodes N] [--base-port PORT] [--host NAME] [--overwrite]\n"
         "       hardcharger cluster up   --dir DIR [--server PATH]\n"
         "\n"
         "A Hardcharger cluster on this machine. init writes to DIR: a cluster id, the cluster CA\n"
         "and a certificate per node (pki/), one config per node (node-N.yaml: its client port\n"
         "PORT+2(N-1) and cluster port PORT+2(N-1)+1, its peers, the shared administrator\n"
         "password and secret key) and the init.sql every node runs (attach shared storage\n"
         "there). up starts every node of DIR as a child process, prefixes its log lines with\n"
         "its name, keeps their pids in DIR/cluster-up.pids, and stops them all on Ctrl-C, a\n"
         "hangup, or when one of them stops on its own; or start a node yourself with\n"
         "hardcharger-server --config DIR/node-N.yaml. Then: hardcharger --no-tls --port PORT.\n";
}

int Init(int argc, char** argv) {
  CommandLine cl;
  std::string dir, host = "localhost", cluster_id;
  int nodes = 3, base_port = 31337;
  bool overwrite = false, help = false, web_ui = true;
  cl.Value("dir", 0, "DIR", "Where the cluster's files go", &dir);
  cl.Int("nodes", 0, "N", "How many nodes (default: 3)", &nodes);
  cl.Int("base-port", 0, "PORT", "The first node's client port; each node takes two ports from there (default: 31337)", &base_port);
  cl.Value("host", 0, "NAME", "The name or address the nodes reach each other under (default: localhost); another "
           "machine's name or address makes every node listen on every interface, client ports too", &host);
  cl.Value("cluster-id", 0, "UUID", "The cluster's id (default: a new one)", &cluster_id);
  cl.Bool("web-ui", 0, "Serve the web UI on each node (default: on; off for a server build without it)", &web_ui);
  cl.Flag("overwrite", 0, "Replace files that exist", &overwrite);
  cl.Flag("help", '?', "Show this help", &help);
  std::string positional;
  if (auto error = cl.Parse(argc, argv, &positional)) throw std::runtime_error(*error);
  if (help) {
    Usage(std::cout);
    cl.PrintHelp(std::cout);
    return 0;
  }
  if (!positional.empty()) throw std::runtime_error("unexpected argument '" + positional + "'");
  if (dir.empty()) throw std::runtime_error("--dir is required");
  if (nodes < 1 || nodes > 64) throw std::runtime_error("--nodes must be from 1 to 64");
  if (base_port < 1 || base_port + 2 * nodes - 1 > 65535) throw std::runtime_error("--base-port leaves no room for the nodes' ports");
  if (host.empty() || host.find_first_of(",/ \t") != std::string::npos) throw std::runtime_error("--host must be a host name");
  if (cluster_id.empty()) cluster_id = RandomClusterId();

  std::error_code ec;
  const fs::path root = fs::absolute(fs::path(dir), ec);
  fs::create_directories(root / "pki", ec);
  if (ec) throw std::runtime_error("could not create " + (root / "pki").string());
  const CaFiles ca = MintClusterCa(cluster_id, "Hardcharger cluster CA (" + root.filename().string() + ")", 3650, root / "pki", overwrite);
  // The nodes listen where --host reaches them: loopback for a lab on this machine alone,
  // every interface for a name or address other machines use (the client ports are
  // plaintext, so the output says so). An address goes into the certificates as one.
  const bool loopback = IsLoopback(host);
  const std::string listen = loopback ? "127.0.0.1" : "0.0.0.0";
  std::vector<std::string> dns_names{"localhost"}, ip_addresses{"127.0.0.1"};
  (IsIpAddress(host) ? ip_addresses : dns_names).push_back(host);
  const std::string password = RandomPassword();
  const std::string secret_key = RandomHex(32);
  auto client_port = [&](int n) { return base_port + 2 * (n - 1); };
  auto cluster_port = [&](int n) { return base_port + 2 * (n - 1) + 1; };

  const fs::path init_sql = root / "init.sql";
  if (overwrite || !fs::exists(init_sql, ec)) {
    std::ofstream out(init_sql, std::ios::trunc);
    out << "-- Runs on every node of the cluster at startup (init_sql_commands_file). The nodes of a\n"
           "-- cluster see the same catalogs: attach the storage they share here, for example a\n"
           "-- DuckLake with its metadata in PostgreSQL and its data in a bucket:\n"
           "--   ATTACH 'ducklake:postgres:host=db dbname=lake' AS lake (DATA_PATH 's3://bucket/lake/');\n"
           "--   USE lake;\n"
           "-- Until then every node starts with an empty in-memory database of its own.\n";
  }
  for (int n = 1; n <= nodes; ++n) {
    const std::string node = NodeName(n);
    const NodeFiles files = MintNodeCertificate(cluster_id, node, ca.cert, ca.key, dns_names, ip_addresses, 825,
                                                root / "pki", overwrite);
    const fs::path config = root / (node + ".yaml");
    if (!overwrite && fs::exists(config, ec)) throw std::runtime_error(config.string() + " exists; --overwrite replaces it");
    std::ostringstream yaml;
    yaml << "# " << node << " of the Hardcharger cluster in " << root.string() << ", made by `hardcharger cluster init`.\n"
         << "# Start it: hardcharger-server --config " << config.string() << "\n"
         << "# Connect:  hardcharger --no-tls --port " << client_port(n) << " --username hardcharger\n"
         << "host: " << listen << "\n"
         << "port: " << client_port(n) << "\n"
         << "database: \":memory:\"\n"
         << "init_sql_commands_file: " << YamlQuoted(init_sql.string()) << "\n"
         << "admin_username: hardcharger\n"
         << "admin_password: " << YamlQuoted(password) << "   # the same on every node\n"
         << "secret_key: " << YamlQuoted(secret_key) << "   # the same on every node: a token works on any node\n"
         << "web_ui: " << (web_ui ? "true" : "false") << "\n"
         << "enable_instrumentation: true\n"
         << "instrumentation_db_path: " << YamlQuoted((root / (node + "-instrumentation.duckdb")).string()) << "\n"
         << "cluster_id: " << cluster_id << "\n"
         << "cluster_node_name: " << node << "\n"
         << "cluster_port: " << cluster_port(n) << "\n"
         << "cluster_advertise_url: https://" << host << ":" << cluster_port(n) << "\n"
         << "cluster_client_url: http://" << host << ":" << client_port(n) << "/chargewire   # a scan's shares go straight to the client\n"
         << "cluster_ca_cert: " << YamlQuoted(ca.cert.string()) << "\n"
         << "cluster_cert: " << YamlQuoted(files.cert.string()) << "\n"
         << "cluster_key: " << YamlQuoted(files.key.string()) << "\n"
         << "cluster_peers:\n";
    for (int m = 1; m <= nodes; ++m) {
      if (m != n) yaml << "  - https://" << host << ":" << cluster_port(m) << "\n";
    }
    // The password and the secret key are in it.
    WritePrivateFile(config, yaml.str(), overwrite);
  }
  std::cout << "cluster " << cluster_id << ", " << nodes << " node" << (nodes == 1 ? "" : "s") << ", in " << root.string() << ":\n";
  for (int n = 1; n <= nodes; ++n) {
    std::cout << "  " << NodeName(n) << "  " << (root / (NodeName(n) + ".yaml")).string() << "   client port " << client_port(n)
              << ", cluster port " << cluster_port(n) << "\n";
  }
  std::cout << "  pki/    the cluster CA and the node certificates\n"
            << "  init.sql  runs on every node: attach the storage the nodes share there\n"
            << "\nadministrator: hardcharger / " << password << "   (in every node-N.yaml, readable by you alone)\n"
            << "\nstart the cluster:   hardcharger cluster up --dir " << root.string() << "\n"
            << "or one node:         hardcharger-server --config " << (root / "node-1.yaml").string() << "\n"
            << "connect to a node:   hardcharger --no-tls --port " << client_port(1) << " --username hardcharger\n"
            << "see the cluster:     SELECT node_name, state, alive FROM hardcharger_cluster_members();\n";
  if (web_ui) std::cout << "web UI:              http://localhost:" << client_port(1) << "/ui/\n";
  if (!loopback) {
    std::cout << "\nThe nodes listen on every interface for " << host << ", the client ports (plaintext) too: keep the\n"
                 "lab behind a firewall, or put a TLS listener in front of them.\n";
  }
  return 0;
}

#ifndef _WIN32

fs::path OwnExecutable() {
#ifdef __APPLE__
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
    std::error_code ec;
    buffer.resize(std::strlen(buffer.c_str()));
    const fs::path resolved = fs::canonical(buffer, ec);
    return ec ? fs::path(buffer) : resolved;
  }
#else
  std::error_code ec;
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  if (!ec) return exe;
#endif
  return {};
}

// hardcharger-server beside this executable, else on PATH.
std::string FindServer(const std::string& given) {
  if (!given.empty()) return given;
  const fs::path own = OwnExecutable();
  std::error_code ec;
  if (!own.empty()) {
    const fs::path beside = own.parent_path() / "hardcharger-server";
    if (fs::exists(beside, ec)) return beside.string();
  }
  return "hardcharger-server";  // execvp searches PATH
}

struct Child {
  std::string name;
  pid_t pid = -1;
  int out = -1;  // its stdout and stderr, one pipe
  int status = -1;
  std::thread reader;
};

std::mutex g_print;
std::atomic<int> g_signals{0};

void OnSignal(int) { g_signals.fetch_add(1); }

void Say(const std::string& line) {
  std::lock_guard lock(g_print);
  std::cerr << line << "\n";
}

int Up(int argc, char** argv) {
  CommandLine cl;
  std::string dir, server;
  bool help = false;
  cl.Value("dir", 0, "DIR", "The cluster's directory (hardcharger cluster init)", &dir);
  cl.Value("server", 0, "PATH", "The hardcharger-server to run (default: the one beside this program, else on PATH)", &server);
  cl.Flag("help", '?', "Show this help", &help);
  std::string positional;
  if (auto error = cl.Parse(argc, argv, &positional)) throw std::runtime_error(*error);
  if (help) {
    Usage(std::cout);
    cl.PrintHelp(std::cout);
    return 0;
  }
  if (!positional.empty()) throw std::runtime_error("unexpected argument '" + positional + "'");
  if (dir.empty()) throw std::runtime_error("--dir is required");
  std::error_code ec;
  const fs::path root = fs::absolute(fs::path(dir), ec);
  std::vector<fs::path> configs;
  for (const auto& entry : fs::directory_iterator(root, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.starts_with("node-") && name.ends_with(".yaml")) configs.push_back(entry.path());
  }
  if (ec) throw std::runtime_error("could not read " + root.string());
  if (configs.empty()) throw std::runtime_error("no node-N.yaml in " + root.string() + " (hardcharger cluster init writes them)");
  std::sort(configs.begin(), configs.end(), [](const fs::path& a, const fs::path& b) {
    auto number = [](const fs::path& p) { return std::stoi(p.stem().string().substr(5)); };
    try {
      return number(a) < number(b);
    } catch (const std::exception&) {
      return a < b;
    }
  });
  const std::string binary = FindServer(server);
  // Where the nodes' pids are while they run, for whoever has to find them by hand.
  const fs::path pids_file = root / "cluster-up.pids";

  // Ctrl-C, a TERM and a hangup (the terminal closing) stop the nodes; a second one stops
  // them at once.
  struct sigaction action {};
  action.sa_handler = OnSignal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  sigaction(SIGHUP, &action, nullptr);

  std::vector<std::unique_ptr<Child>> children;
  for (const fs::path& config : configs) {
    auto child = std::make_unique<Child>();
    child->name = config.stem().string();
    int pipe_fds[2];
    if (pipe(pipe_fds) != 0) throw std::runtime_error("could not make a pipe");
    // Neither end reaches a later node (a node holding another's pipe open would keep its
    // reader waiting after that node is gone); the child's dup2 clears the flag on 1 and 2.
    fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC);
    // Everything the child needs is built before the fork: between fork and exec, with the
    // reader threads of the earlier nodes alive, nothing may allocate.
    const std::string config_text = config.string();
    const char* const child_argv[] = {binary.c_str(), "--config", config_text.c_str(), "--no-banner", nullptr};
    const bool by_path = binary.find('/') != std::string::npos;
    const pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("could not fork");
    if (pid == 0) {
      dup2(pipe_fds[1], STDOUT_FILENO);
      dup2(pipe_fds[1], STDERR_FILENO);
      // Its own signals come from us, not from the terminal's Ctrl-C.
      setpgid(0, 0);
#ifdef __linux__
      // And if we die without stopping it, the kernel stops it.
      prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
      if (by_path) {
        execv(child_argv[0], const_cast<char* const*>(child_argv));
      } else {
        execvp(child_argv[0], const_cast<char* const*>(child_argv));
      }
      const char* message = "could not start the server: ";
      (void)!write(STDERR_FILENO, message, std::strlen(message));
      const char* reason = std::strerror(errno);
      (void)!write(STDERR_FILENO, reason, std::strlen(reason));
      (void)!write(STDERR_FILENO, "\n", 1);
      _exit(127);
    }
    close(pipe_fds[1]);
    child->pid = pid;
    child->out = pipe_fds[0];
    Child* raw = child.get();
    child->reader = std::thread([raw] {
      std::string line;
      char buffer[4096];
      while (true) {
        const ssize_t n = read(raw->out, buffer, sizeof buffer);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
          if (buffer[i] == '\n') {
            Say("[" + raw->name + "] " + line);
            line.clear();
          } else {
            line += buffer[i];
          }
        }
      }
      if (!line.empty()) Say("[" + raw->name + "] " + line);
    });
    Say("[cluster] started " + child->name + " (pid " + std::to_string(pid) + "): " + binary + " --config " + config.string());
    children.push_back(std::move(child));
  }
  {
    std::ostringstream pids;
    for (const auto& child : children) pids << child->name << " " << child->pid << "\n";
    std::ofstream out(pids_file, std::ios::trunc);
    out << pids.str();
  }

  auto running = [&] {
    return std::count_if(children.begin(), children.end(), [](const auto& c) { return c->status == -1; });
  };
  auto reap = [&] {
    bool any = false;
    for (auto& child : children) {
      if (child->status != -1) continue;
      int status = 0;
      const pid_t done = waitpid(child->pid, &status, WNOHANG);
      if (done == child->pid) {
        child->status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        Say("[cluster] " + child->name + " exited with status " + std::to_string(child->status));
        any = true;
      }
    }
    return any;
  };
  int signals_seen = 0;
  bool stopping = false;
  bool node_failed = false;
  bool second_term_sent = false;
  std::chrono::steady_clock::time_point stop_asked{};
  auto stop_all = [&](int signal) {
    for (auto& child : children) {
      if (child->status == -1) kill(child->pid, signal);
    }
  };
  auto start_stopping = [&](const std::string& why) {
    // A node drains on its first TERM (finishes running statements) and stops at once
    // on a second; a lab's nodes get the second a moment later, so Ctrl-C is prompt.
    stopping = true;
    stop_asked = std::chrono::steady_clock::now();
    Say("[cluster] " + why + "; stopping " + std::to_string(running()) + " node(s), Ctrl-C again to kill them");
    stop_all(SIGTERM);
  };
  while (running() > 0) {
    if (reap() && !stopping) {
      // A node that stops on its own (a port taken, a bad config) takes the lab down: half
      // a cluster is not what was asked for.
      node_failed = true;
      start_stopping("a node stopped on its own");
    }
    const int seen = g_signals.load();
    if (seen > signals_seen) {
      signals_seen = seen;
      if (!stopping) {
        start_stopping("stopping");
      } else {
        Say("[cluster] killing the nodes");
        stop_all(SIGKILL);
      }
    }
    if (stopping && !second_term_sent && std::chrono::steady_clock::now() - stop_asked > std::chrono::seconds(1)) {
      second_term_sent = true;
      stop_all(SIGTERM);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  for (auto& child : children) {
    if (child->reader.joinable()) child->reader.join();
    close(child->out);
  }
  fs::remove(pids_file, ec);
  const bool failed = node_failed || std::any_of(children.begin(), children.end(), [&](const auto& c) {
    // A node we stopped exits 0 (or by our signal); anything else is its own failure.
    return c->status != 0 && !(stopping && (c->status == 128 + SIGTERM || c->status == 128 + SIGKILL));
  });
  Say(std::string("[cluster] ") + (failed ? "a node failed" : "stopped"));
  return failed ? 1 : 0;
}

#else

int Up(int, char**) {
  throw std::runtime_error("hardcharger cluster up is not available on Windows yet: start each node with "
                           "hardcharger-server --config DIR\\node-N.yaml");
}

#endif

}  // namespace

int ClusterMain(int argc, char** argv) {
  const std::string command = argc >= 2 ? argv[1] : "";
  try {
    if (command == "init") return Init(argc - 1, argv + 1);
    if (command == "up") return Up(argc - 1, argv + 1);
    if (command == "--help" || command == "-?" || command == "help" || command.empty()) {
      Usage(command.empty() ? std::cerr : std::cout);
      return command.empty() ? 1 : 0;
    }
    throw std::runtime_error("unknown command '" + command + "' (init, up; certificates: hardcharger cluster-cert)");
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << std::endl;
    std::cerr << "Try 'hardcharger cluster --help' for more information." << std::endl;
    return 1;
  }
}

}  // namespace hardcharger::client
