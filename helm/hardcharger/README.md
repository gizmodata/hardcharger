# Hardcharger Helm chart

A Hardcharger cluster on Kubernetes: `cluster.nodes` servers as a StatefulSet that trust each
other through a cluster CA, find each other through their stable pod names (or a PostgreSQL
access-control store), and run one statement across the nodes over the storage they share.

Each Hardcharger release publishes the chart under the server's version (its default image is
that release's):

```bash
helm install lake oci://ghcr.io/gizmodata/charts/hardcharger --version 2.15.0 --set cluster.nodes=3
kubectl port-forward svc/lake-hardcharger 31337
hardcharger --no-tls --port 31337 --username hardcharger   # the password: see NOTES
```

Then `SELECT node_name, state, alive FROM hardcharger_cluster_members()`. The
[distributed query guide](../../docs/distributed.md) explains how the cluster plans and runs
statements, and its settings.

### Try a shared DuckLake

From a checkout, install a three-node demo with its own PostgreSQL server
and MinIO bucket. Use a disposable namespace with a default storage class.

Use `helm install` and `helm upgrade` with cluster access for the quickstart.
Offline rendering with `helm template`, client-side dry runs and GitOps renderers
such as Argo CD cannot look up the existing Secret or check for leftover volumes.
They generate fresh passwords on each render. Applying that output to an
existing installation can lock the pods out of their storage.

```bash
helm install lake ./helm/hardcharger --namespace hc-demo --create-namespace \
  --set quickstart.enabled=true --wait --timeout 6m
helm test lake --namespace hc-demo
```

Every node opens the same `lake` catalog and uses PostgreSQL for membership
and grants. The demo uses unencrypted connections to its storage services.
Read [Kubernetes in five minutes](../../docs/kubernetes-in-five-minutes.md)
for the first query, upgrade behavior and cleanup.

### Client sessions and upgrades

With multiple nodes, the client Service sends every connection to pod 0
of the StatefulSet. Chargewire sessions and web sign-ins live in one
server process. A load balancer or Ingress can change the source IP
between connections. The headless Service still selects all nodes for
distributed work. If pod 0 is unavailable, new clients must wait for it
to become ready and reconnect after a restart.

Upgrading a multi-node installation or scaling between one and several
nodes changes the client Service selector. Plan for clients to reconnect
and sign in again. A one-node installation retains its original selector
and ClientIP affinity.

### Storage and configuration

By default the chart runs only the nodes. A distributed statement reads
storage every node reaches: object storage (a DuckLake on S3, GCS or Azure, attached with
`server.initSql`), or a shared filesystem mounted on every pod with `extraVolumes` and
`extraVolumeMounts` (NFS, EFS, a ReadWriteMany volume). From a checkout, `./helm/hardcharger`
installs the same chart.

Every value is a server option under its own name (`hardcharger-server --help`); the chart
only adds the Kubernetes resources around them.

| Value | Default | What it is |
| --- | --- | --- |
| `quickstart.enabled` | `false` | Install PostgreSQL and MinIO and open `lake` before running `server.initSql`. Leave `rbacStore` at its defaults. |
| `quickstart.postgres.size` | `2Gi` | PostgreSQL persistent volume size |
| `quickstart.minio.size` | `10Gi` | MinIO persistent volume size |
| `quickstart.postgres.image`, `quickstart.minio.image`, `quickstart.minio.clientImage` | See `values.yaml` | Digest-pinned images for PostgreSQL, MinIO and bucket creation |
| `cluster.nodes` | `3` | Nodes (pods). Each is named after its pod: `<release>-hardcharger-0`, ... |
| `cluster.id` | derived from the release | The cluster's UUID, the same on every node and upgrade |
| `cluster.port` | `31339` | The node-to-node listener; the headless Service `<fullname>-nodes` carries it, never an Ingress |
| `cluster.exchangePort` | `31340` | The nodes' second port to each other (rows of distributed statements, the same node certificates); on the headless Service beside `cluster.port`, never an Ingress |
| `cluster.role` | `both` | `coordinator`, `worker` or `both` |
| `cluster.distribution` | `auto` | `auto`, `off` or `force` (`SET hardcharger.distribution` per session) |
| `cluster.heartbeatSeconds` | `2` | how often a node records itself and reads the others |
| `cluster.clientUrl` | `""` | where clients reach each pod's own client port (with `$(POD_NAME)`), for clients that read a scan's shares straight from the nodes; only for clients that can reach the pods |
| `cluster.stageMemoryBytes` | `0` | a cap per node on the staged rows of distributed statements, past which they spill to the pod's private scratch directory (`0`: none; they live in the engine's buffer pool, under the memory limit) |
| `cluster.regenerateCertificates` | `false` | set for one upgrade to mint new node certificates under the kept CA (the nodes restart to load them); before `cluster.certificateDays` runs out |
| `server.scratchVolume.enabled` | `true` | the server's scratch space (profiles, staged rows spilled past the memory budget) on an emptyDir at `/tmp` |
| `server.scratchVolume.sizeLimit` | `""` | a size limit for it (`20Gi`): the pod is evicted rather than the node's disk filled |
| `cluster.exchangeBloomMaxBytes` | `67108864` | maximum bytes per exchange Bloom filter, rounded down to a power of two (8 KiB through 64 MiB) |
| `cluster.certificates` | `generated` | `generated`: the chart mints a CA and a certificate per node, kept across upgrades (the CA's key in `<fullname>-cluster-ca`, mounted by no pod); the node's name is the certificate's CN (`cluster_identity_source: subject_cn`). `secret`: your own, in `cluster.certificatesSecret`, with `cluster-ca.pem` and `<pod>.pem` / `<pod>.key` per pod carrying the `hardcharger://<cluster id>/<pod>` URI (as `hardcharger cluster-cert create-node` or cert-manager issue) |
| `cluster.certificatesSecret` | `""` | the Secret with your certificates, for `cluster.certificates: secret` |
| `cluster.certificateDays` | `825` | how long the chart's node certificates last |
| `server.initSql` | a comment | SQL every node runs at startup: attach the shared storage (a DuckLake, Parquet on object storage), create secrets, `USE` the lake |
| `server.database` | `:memory:` | Each node's own database; the cluster's data lives in the lake |
| `server.duckdb` | `{}` | DuckDB startup settings per pod, for example `{ threads: 4, preserve_insertion_order: false }`. Each entry becomes a `HARDCHARGER_DUCKDB_<SETTING>` variable. |
| `server.extraEnv` | `{}` | More options as `HARDCHARGER_<NAME>` variables |
| `auth.adminPassword`, `auth.secretKey` | generated, kept | Or `auth.existingSecret` with `HARDCHARGER_ADMIN_PASSWORD` and `HARDCHARGER_SECRET_KEY` |
| `rbacStore.uri` | none | A PostgreSQL store: users, roles, grants, and the cluster's membership and object log (then no peer list is needed); or `rbacStore.existingSecret` with `HARDCHARGER_RBAC_STORE_URI` |
| `rbacStore.shared` | `false` | share the store's users, roles and grants with another cluster on purpose (`rbac_store_shared`) |
| `extraVolumes`, `extraVolumeMounts` | `[]` | Mounted by every node (shared storage, credentials) |
| `service.type` | `ClusterIP` | The clients' Service on `server.port`; sessions stick to a node |

Quote integers larger than 2^53 in `server.duckdb` and `server.extraEnv` to preserve every
digit. Helm can round unquoted values while reading a values file.

Nodes exchange rows directly on `cluster.exchangePort` by default. To exchange them through
object storage instead (nodes that can't reach each other, or in different zones), set the
server options through `server.extraEnv`, and the storage's credentials as DuckDB secrets in
`server.initSql`:

```yaml
server:
  extraEnv:
    CLUSTER_EXCHANGE_MODE: object_store
    CLUSTER_EXCHANGE_LOCATION: s3://my-cluster-exchange/hardcharger
```

Without a store, every pod gets the whole peer list and skips its own URL. Scaling
`cluster.nodes` up mints certificates for the new pods on upgrade; scaling down leaves the
departed nodes' rows until they age out.

The chart's tests are in `server/tests/test_helm_chart.py` (marker `helm`): they lint and
render it, and check every variable it sets against the server's own option list.
Run `python server/tests/helm_quickstart_smoke.py` for a separate live check
with kind, Helm and kubectl. It creates and removes its own kind cluster,
checks cross-node sign-in, verifies distributed CTAS and GROUP BY in SQL
Monitor and checks that an upgrade keeps credentials and data.

## Certificates, GitOps and renewal

With `cluster.certificates: generated` the chart mints a cluster CA and a certificate per pod
at install and keeps them across upgrades by looking the Secrets up in the cluster
(`lookup`). That holds for `helm install` and `helm upgrade` only: `helm template`, `--dry-run`
and GitOps controllers that render without a cluster (ArgoCD, Flux) see no existing Secret
and would mint new ones on every sync, which the running nodes would not trust, and
`auth.adminPassword` would change too. Under GitOps, mint the certificates once
(`hardcharger cluster-cert`), put them in a Secret, and set `cluster.certificates: secret`,
`cluster.certificatesSecret` and `auth.existingSecret`.

Node certificates last `cluster.certificateDays` (825 by default) and nothing renews them on
its own. Before they run out, upgrade once with `--set cluster.regenerateCertificates=true`:
the chart mints new node certificates under the kept CA and the pods restart to load them
(one at a time, the StatefulSet's way); the next upgrade without the flag keeps them.
