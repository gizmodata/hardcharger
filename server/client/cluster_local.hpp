// hardcharger cluster init | up: a cluster on one machine, GizmoEdge style, in two commands.
//
//   hardcharger cluster init --dir ./lab [--nodes 3] [--base-port 31337] [--host localhost]
//   hardcharger cluster up --dir ./lab
//
// init writes everything the nodes need and nothing the user must understand first: a
// cluster id, the cluster CA and a certificate per node (cluster-cert), one plain YAML
// config per node (its ports, its peers, where its certificates are, the shared
// administrator password and secret key) and an init.sql every node runs, all in --dir.
// up starts every node of --dir as a child process (hardcharger-server --config
// node-N.yaml), prefixes each node's log lines with its name, and stops them all on
// Ctrl-C. Each node can also be started by hand: hardcharger-server --config ./lab/node-2.yaml.
#pragma once

namespace hardcharger::client {

// argv[0] is "cluster"; returns the process exit status.
int ClusterMain(int argc, char** argv);

}  // namespace hardcharger::client
