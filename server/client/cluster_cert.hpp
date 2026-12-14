// hardcharger cluster-cert: the certificates a self-hosted cluster needs (README,
// "Clusters"), without cert-manager or an openssl command line to get right:
//
//   hardcharger cluster-cert create-ca   --cluster-id UUID --out-dir DIR
//   hardcharger cluster-cert create-node --cluster-id UUID --node NAME --ca-cert FILE --ca-key FILE
//                                        --out-dir DIR [--dns a,b] [--ip x,y] [--days N]
//
// create-ca writes DIR/cluster-ca.pem and DIR/cluster-ca.key (a P-256 key, the file
// readable by its owner only): the CA every node certificate chains to, and the only
// thing the cluster port trusts. create-node writes DIR/NAME.pem (the node's certificate,
// then the CA's, as cluster_cert wants a chain) and DIR/NAME.key: a certificate for both
// sides of a node-to-node connection (serverAuth and clientAuth), with the node's
// identity hardcharger://<cluster_id>/<NAME> as its SAN URI, NAME and the names in --dns
// as DNS names, and the addresses in --ip, so peers can verify the node under the URL
// they reach it at. Existing files are never replaced unless --overwrite.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace hardcharger::client {

// argv[0] is "cluster-cert"; returns the process exit status.
int ClusterCertMain(int argc, char** argv);

// The same, as functions (hardcharger cluster init uses them); each throws
// std::runtime_error with the message the command would print.
struct CaFiles {
  std::filesystem::path cert;
  std::filesystem::path key;
};
CaFiles MintClusterCa(const std::string& cluster_id, const std::string& name, int days,
                      const std::filesystem::path& dir, bool overwrite);

struct NodeFiles {
  std::filesystem::path cert;  // the node's certificate, then the CA's
  std::filesystem::path key;
  std::string identity;        // hardcharger://<cluster_id>/<node>
};
NodeFiles MintNodeCertificate(const std::string& cluster_id, const std::string& node,
                              const std::filesystem::path& ca_cert, const std::filesystem::path& ca_key,
                              const std::vector<std::string>& dns, const std::vector<std::string>& ips, int days,
                              const std::filesystem::path& dir, bool overwrite);

// A random version-4 UUID, lower case.
std::string RandomClusterId();

// Writes `text` to `path` as a file readable by its owner alone from the moment it exists
// (a key, a config with a password); refuses an existing file unless `overwrite`. Throws
// std::runtime_error.
void WritePrivateFile(const std::filesystem::path& path, const std::string& text, bool overwrite);

}  // namespace hardcharger::client
