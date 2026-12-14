#include "cluster_cert.hpp"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cctype>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "options.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hardcharger::client {

namespace {

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;

std::string OpenSslError(const std::string& what) {
  const unsigned long code = ERR_get_error();
  char text[256] = {};
  if (code != 0) ERR_error_string_n(code, text, sizeof text);
  return what + (code != 0 ? std::string(": ") + text : std::string());
}

bool IsUuid(const std::string& text) {
  static const std::regex kUuid("^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
  return std::regex_match(text, kUuid);
}

std::string Lower(std::string text) {
  for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

std::vector<std::string> Split(const std::string& list) {
  std::vector<std::string> out;
  std::stringstream stream(list);
  std::string item;
  while (std::getline(stream, item, ',')) {
    const auto start = item.find_first_not_of(" \t");
    const auto end = item.find_last_not_of(" \t");
    if (start != std::string::npos) out.push_back(item.substr(start, end - start + 1));
  }
  return out;
}

// A name that goes into an extension's text form, so no ',' or control character.
void CheckName(const std::string& what, const std::string& value) {
  if (value.empty()) throw std::runtime_error(what + " must not be empty");
  for (const char c : value) {
    if (c == ',' || c == '/' || c == '"' || static_cast<unsigned char>(c) <= ' ') {
      throw std::runtime_error(what + " '" + value + "' must not contain ',', '/', '\"' or whitespace");
    }
  }
}

Key NewKey() {
  Key key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"), EVP_PKEY_free);
  if (!key) throw std::runtime_error(OpenSslError("could not generate a P-256 key"));
  return key;
}

void SetRandomSerial(X509* cert) {
  unsigned char bytes[16];
  if (RAND_bytes(bytes, sizeof bytes) != 1) throw std::runtime_error(OpenSslError("no random serial"));
  bytes[0] &= 0x7F;  // positive
  BIGNUM* number = BN_bin2bn(bytes, sizeof bytes, nullptr);
  ASN1_INTEGER* serial = X509_get_serialNumber(cert);
  if (number == nullptr || BN_to_ASN1_INTEGER(number, serial) == nullptr) {
    BN_free(number);
    throw std::runtime_error(OpenSslError("could not set the serial number"));
  }
  BN_free(number);
}

void AddExtension(X509* cert, X509* issuer, int nid, const std::string& value) {
  X509V3_CTX context;
  X509V3_set_ctx_nodb(&context);
  X509V3_set_ctx(&context, issuer, cert, nullptr, nullptr, 0);
  X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &context, nid, value.c_str());
  if (extension == nullptr) {
    throw std::runtime_error(OpenSslError("could not build the " + std::string(OBJ_nid2sn(nid)) + " extension"));
  }
  const int added = X509_add_ext(cert, extension, -1);
  X509_EXTENSION_free(extension);
  if (added != 1) throw std::runtime_error(OpenSslError("could not add the " + std::string(OBJ_nid2sn(nid)) + " extension"));
}

Cert NewCertificate(const std::string& common_name, const std::string& organization, EVP_PKEY* key, int days) {
  Cert cert(X509_new(), X509_free);
  if (!cert) throw std::runtime_error(OpenSslError("could not create a certificate"));
  if (X509_set_version(cert.get(), X509_VERSION_3) != 1) throw std::runtime_error(OpenSslError("version"));
  SetRandomSerial(cert.get());
  // From five minutes ago, for a peer whose clock is a little behind.
  if (X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300) == nullptr ||
      X509_gmtime_adj(X509_getm_notAfter(cert.get()), static_cast<long>(days) * 86400) == nullptr) {
    throw std::runtime_error(OpenSslError("could not set the validity"));
  }
  X509_NAME* subject = X509_get_subject_name(cert.get());
  if (!organization.empty() &&
      X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_UTF8,
                                 reinterpret_cast<const unsigned char*>(organization.c_str()), -1, -1, 0) != 1) {
    throw std::runtime_error(OpenSslError("could not set the subject"));
  }
  if (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8,
                                 reinterpret_cast<const unsigned char*>(common_name.c_str()), -1, -1, 0) != 1) {
    throw std::runtime_error(OpenSslError("could not set the subject"));
  }
  if (X509_set_pubkey(cert.get(), key) != 1) throw std::runtime_error(OpenSslError("could not set the public key"));
  return cert;
}

void Sign(X509* cert, EVP_PKEY* key) {
  if (X509_sign(cert, key, EVP_sha256()) == 0) throw std::runtime_error(OpenSslError("could not sign the certificate"));
}

std::string Pem(X509* cert) {
  Bio bio(BIO_new(BIO_s_mem()), BIO_free);
  if (!bio || PEM_write_bio_X509(bio.get(), cert) != 1) throw std::runtime_error(OpenSslError("could not encode the certificate"));
  char* data = nullptr;
  const long length = BIO_get_mem_data(bio.get(), &data);
  return std::string(data, static_cast<std::size_t>(length));
}

std::string Pem(EVP_PKEY* key) {
  Bio bio(BIO_new(BIO_s_mem()), BIO_free);
  if (!bio || PEM_write_bio_PKCS8PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
    throw std::runtime_error(OpenSslError("could not encode the private key"));
  }
  char* data = nullptr;
  const long length = BIO_get_mem_data(bio.get(), &data);
  return std::string(data, static_cast<std::size_t>(length));
}

Cert ReadCertificate(const std::string& path) {
  Bio bio(BIO_new_file(path.c_str(), "r"), BIO_free);
  if (!bio) throw std::runtime_error("could not open " + path);
  Cert cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr), X509_free);
  if (!cert) throw std::runtime_error(OpenSslError("not a PEM certificate: " + path));
  return cert;
}

Key ReadKey(const std::string& path) {
  Bio bio(BIO_new_file(path.c_str(), "r"), BIO_free);
  if (!bio) throw std::runtime_error("could not open " + path);
  Key key(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
  if (!key) throw std::runtime_error(OpenSslError("not a PEM private key: " + path));
  return key;
}

// Writes `text` to `path` (refusing an existing file unless `overwrite`).
void WriteFile(const std::filesystem::path& path, const std::string& text, bool overwrite, bool secret) {
  if (secret) {
    WritePrivateFile(path, text, overwrite);
    return;
  }
  std::error_code ec;
  if (!overwrite && std::filesystem::exists(path, ec)) {
    throw std::runtime_error(path.string() + " exists; --overwrite replaces it");
  }
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) throw std::runtime_error("could not write " + path.string());
  out << text;
}

void Usage(std::ostream& out) {
  out << "Usage: hardcharger cluster-cert create-ca   --cluster-id UUID --out-dir DIR [--days N] [--overwrite]\n"
         "       hardcharger cluster-cert create-node --cluster-id UUID --node NAME --ca-cert FILE --ca-key FILE\n"
         "                                            --out-dir DIR [--dns a,b] [--ip x,y] [--days N] [--overwrite]\n"
         "\n"
         "The certificates of a Hardcharger cluster: a CA every node certificate chains to\n"
         "(cluster_ca_cert), and one certificate per node (cluster_cert, cluster_key) with the\n"
         "node's identity hardcharger://<cluster_id>/<NAME> as its SAN URI, NAME and --dns as DNS\n"
         "names and --ip as addresses: the names peers reach the node's cluster port under.\n"
         "create-ca writes DIR/cluster-ca.pem and DIR/cluster-ca.key; create-node DIR/NAME.pem\n"
         "(the node's certificate and the CA's) and DIR/NAME.key. Keys are P-256, readable by\n"
         "their owner only. Existing files are kept unless --overwrite.\n";
}

int CreateCa(int argc, char** argv) {
  CommandLine cl;
  std::string cluster_id, out_dir, name = "Hardcharger cluster CA";
  int days = 3650;
  bool overwrite = false, help = false;
  cl.Value("cluster-id", 0, "UUID", "The cluster's id (cluster_id on every node)", &cluster_id);
  cl.Value("out-dir", 0, "DIR", "Where cluster-ca.pem and cluster-ca.key go", &out_dir);
  cl.Value("name", 0, "TEXT", "The CA's common name (default: Hardcharger cluster CA)", &name);
  cl.Int("days", 0, "N", "Valid for N days (default: 3650)", &days);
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
  if (!IsUuid(cluster_id)) throw std::runtime_error("--cluster-id must be a UUID");
  if (out_dir.empty()) throw std::runtime_error("--out-dir is required");
  if (days < 1) throw std::runtime_error("--days must be at least 1");
  const CaFiles files = MintClusterCa(cluster_id, name, days, out_dir, overwrite);
  std::cout << "cluster CA for " << Lower(cluster_id) << ":\n  " << files.cert.string()
            << "   cluster_ca_cert on every node\n  " << files.key.string()
            << "   keep private: it mints node certificates (create-node)\n";
  return 0;
}

int CreateNode(int argc, char** argv) {
  CommandLine cl;
  std::string cluster_id, node, ca_cert, ca_key, out_dir, dns, ip;
  int days = 825;
  bool overwrite = false, help = false;
  cl.Value("cluster-id", 0, "UUID", "The cluster's id (cluster_id on every node)", &cluster_id);
  cl.Value("node", 0, "NAME", "The node's name (cluster_node_name on it)", &node);
  cl.Value("ca-cert", 0, "FILE", "The cluster CA's certificate (create-ca's cluster-ca.pem)", &ca_cert);
  cl.Value("ca-key", 0, "FILE", "The cluster CA's private key (create-ca's cluster-ca.key)", &ca_key);
  cl.Value("out-dir", 0, "DIR", "Where NAME.pem and NAME.key go", &out_dir);
  cl.Value("dns", 0, "NAMES", "DNS names peers reach the node under, comma-separated (NAME is always one)", &dns);
  cl.Value("ip", 0, "ADDRESSES", "IP addresses peers reach the node under, comma-separated", &ip);
  cl.Int("days", 0, "N", "Valid for N days (default: 825)", &days);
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
  if (!IsUuid(cluster_id)) throw std::runtime_error("--cluster-id must be a UUID");
  CheckName("--node", node);
  if (node == "cluster-ca") throw std::runtime_error("--node cluster-ca would replace the CA's own files");
  for (const char* required : {"ca-cert", "ca-key", "out-dir"}) {
    if (!cl.Given(required)) throw std::runtime_error(std::string("--") + required + " is required");
  }
  if (days < 1) throw std::runtime_error("--days must be at least 1");
  const NodeFiles files = MintNodeCertificate(cluster_id, node, ca_cert, ca_key, Split(dns), Split(ip), days, out_dir, overwrite);
  std::cout << "node certificate for " << node << " in cluster " << Lower(cluster_id) << ":\n  "
            << files.cert.string() << "   cluster_cert\n  " << files.key.string() << "   cluster_key\n  identity "
            << files.identity << "\n";
  return 0;
}

}  // namespace

void WritePrivateFile(const std::filesystem::path& path, const std::string& text, bool overwrite) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
#ifndef _WIN32
  // Created readable by its owner alone, whatever the umask: nothing else ever sees it
  // world-readable, and a file system that keeps no modes fails here instead of pretending.
  const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (overwrite ? O_TRUNC : O_EXCL);
  const int fd = open(path.c_str(), flags, 0600);
  if (fd < 0) {
    if (errno == EEXIST) throw std::runtime_error(path.string() + " exists; --overwrite replaces it");
    throw std::runtime_error("could not write " + path.string() + ": " + std::strerror(errno));
  }
  if (fchmod(fd, 0600) != 0) {
    const int error = errno;
    close(fd);
    throw std::runtime_error("could not make " + path.string() + " private: " + std::strerror(error));
  }
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t n = write(fd, text.data() + written, text.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      const int error = errno;
      close(fd);
      throw std::runtime_error("could not write " + path.string() + ": " + std::strerror(error));
    }
    written += static_cast<std::size_t>(n);
  }
  if (close(fd) != 0) throw std::runtime_error("could not write " + path.string() + ": " + std::strerror(errno));
#else
  if (!overwrite && std::filesystem::exists(path, ec)) {
    throw std::runtime_error(path.string() + " exists; --overwrite replaces it");
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) throw std::runtime_error("could not write " + path.string());
  out << text;
  std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, ec);
#endif
}

CaFiles MintClusterCa(const std::string& cluster_id, const std::string& name, int days,
                      const std::filesystem::path& dir, bool overwrite) {
  if (!IsUuid(cluster_id)) throw std::runtime_error("the cluster id must be a UUID");
  Key key = NewKey();
  // The subject's O names the cluster: two clusters' CAs differ by more than their key.
  Cert cert = NewCertificate(name, "Hardcharger cluster " + Lower(cluster_id), key.get(), days);
  if (X509_set_issuer_name(cert.get(), X509_get_subject_name(cert.get())) != 1) {
    throw std::runtime_error(OpenSslError("issuer"));
  }
  AddExtension(cert.get(), cert.get(), NID_basic_constraints, "critical,CA:TRUE");
  AddExtension(cert.get(), cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign,digitalSignature");
  AddExtension(cert.get(), cert.get(), NID_subject_key_identifier, "hash");
  Sign(cert.get(), key.get());
  CaFiles files{dir / "cluster-ca.pem", dir / "cluster-ca.key"};
  WriteFile(files.cert, Pem(cert.get()), overwrite, false);
  WriteFile(files.key, Pem(key.get()), overwrite, true);
  return files;
}

NodeFiles MintNodeCertificate(const std::string& cluster_id, const std::string& node,
                              const std::filesystem::path& ca_cert, const std::filesystem::path& ca_key,
                              const std::vector<std::string>& dns, const std::vector<std::string>& ips, int days,
                              const std::filesystem::path& dir, bool overwrite) {
  if (!IsUuid(cluster_id)) throw std::runtime_error("the cluster id must be a UUID");
  CheckName("the node name", node);
  Cert issuer = ReadCertificate(ca_cert.string());
  Key issuer_key = ReadKey(ca_key.string());
  if (X509_check_private_key(issuer.get(), issuer_key.get()) != 1) {
    throw std::runtime_error(ca_key.string() + " is not the private key of " + ca_cert.string());
  }
  const std::string identity = "hardcharger://" + Lower(cluster_id) + "/" + node;
  std::string san = "URI:" + identity + ",DNS:" + node;
  for (const auto& name : dns) {
    CheckName("a DNS name", name);
    if (name != node) san += ",DNS:" + name;
  }
  for (const auto& address : ips) {
    CheckName("an IP address", address);
    san += ",IP:" + address;
  }
  Key key = NewKey();
  Cert cert = NewCertificate(node, "", key.get(), days);
  if (X509_set_issuer_name(cert.get(), X509_get_subject_name(issuer.get())) != 1) {
    throw std::runtime_error(OpenSslError("issuer"));
  }
  AddExtension(cert.get(), issuer.get(), NID_basic_constraints, "critical,CA:FALSE");
  AddExtension(cert.get(), issuer.get(), NID_key_usage, "critical,digitalSignature");
  AddExtension(cert.get(), issuer.get(), NID_ext_key_usage, "serverAuth,clientAuth");
  AddExtension(cert.get(), issuer.get(), NID_subject_key_identifier, "hash");
  AddExtension(cert.get(), issuer.get(), NID_authority_key_identifier, "keyid:always");
  AddExtension(cert.get(), issuer.get(), NID_subject_alt_name, san);
  Sign(cert.get(), issuer_key.get());
  NodeFiles files{dir / (node + ".pem"), dir / (node + ".key"), identity};
  WriteFile(files.cert, Pem(cert.get()) + Pem(issuer.get()), overwrite, false);
  WriteFile(files.key, Pem(key.get()), overwrite, true);
  return files;
}

std::string RandomClusterId() {
  unsigned char bytes[16];
  if (RAND_bytes(bytes, sizeof bytes) != 1) throw std::runtime_error(OpenSslError("no random cluster id"));
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);  // version 4
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);  // variant
  static const char* kHex = "0123456789abcdef";
  std::string out;
  for (int i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
    out += kHex[bytes[i] >> 4];
    out += kHex[bytes[i] & 0x0F];
  }
  return out;
}

int ClusterCertMain(int argc, char** argv) {
  const std::string command = argc >= 2 ? argv[1] : "";
  try {
    if (command == "create-ca") return CreateCa(argc - 1, argv + 1);
    if (command == "create-node") return CreateNode(argc - 1, argv + 1);
    if (command == "--help" || command == "-?" || command == "help" || command.empty()) {
      Usage(command.empty() ? std::cerr : std::cout);
      return command.empty() ? 1 : 0;
    }
    throw std::runtime_error("unknown command '" + command + "' (create-ca, create-node)");
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << std::endl;
    std::cerr << "Try 'hardcharger cluster-cert --help' for more information." << std::endl;
    return 1;
  }
}

}  // namespace hardcharger::client
