# Kubernetes in five minutes

Try three Hardcharger nodes with a shared DuckLake. Helm installs PostgreSQL
for cluster membership, accounts, grants and the lake catalog. MinIO stores
the lake's data files. Every node starts in `lake`.

Use an isolated development cluster and a fresh namespace. This demo runs
one instance of each storage service and uses plain HTTP for MinIO and
unencrypted PostgreSQL connections. For production, leave the quickstart
disabled and configure [your own storage and access-control store](../helm/hardcharger/README.md#storage-and-configuration).

## Install

You need Helm, kubectl, the Hardcharger CLI and a Kubernetes cluster with a
default storage class. The pods need access to the image registries and
DuckDB's signed extension repository. Allow 2 GiB for PostgreSQL and 10 GiB
for MinIO, or set `quickstart.postgres.size` and `quickstart.minio.size`
at install time. If the quickstart Secret is absent, Helm needs permission
to `get` the two named PersistentVolumeClaims in the release namespace.
For the release below these are `data-lake-hc-pg-0` and `data-lake-hc-s3-0`.

Use `helm install` and `helm upgrade` with cluster access for the quickstart.
Offline rendering with `helm template`, client-side dry runs and GitOps renderers
such as Argo CD cannot look up the existing Secret or check for leftover volumes.
They generate fresh passwords on each render. Applying that output to an
existing installation can lock the pods out of their storage.

Run from the repository root. Check the current Kubernetes context first.

```bash
kubectl config current-context
helm install lake ./helm/hardcharger --namespace hc-demo --create-namespace \
  --set quickstart.enabled=true --wait --timeout 6m
helm test lake --namespace hc-demo
kubectl --namespace hc-demo port-forward svc/lake-hardcharger 31337
```

Leave the port forward running. In another terminal, pass the generated
administrator password directly to the client.

```bash
HARDCHARGER_PASSWORD="$(kubectl --namespace hc-demo get secret lake-hardcharger-auth \
  -o jsonpath='{.data.HARDCHARGER_ADMIN_PASSWORD}' | base64 -d)" \
  hardcharger --no-tls --host 127.0.0.1 --port 31337 --username hardcharger
```

## Query the lake

Check that `current_database()` returns `lake` and all three nodes are alive.
Create three batches so the workers have separate files to read.

```sql
SELECT current_database();
SELECT node_name, alive FROM hardcharger_cluster_members() ORDER BY node_name;

CREATE TABLE readings AS SELECT range AS id, range % 4 AS sensor FROM range(1000000);
INSERT INTO readings (id, sensor) SELECT range + 1000000, range % 4 FROM range(1000000);
INSERT INTO readings (id, sensor) SELECT range + 2000000, range % 4 FROM range(1000000);

SET hardcharger.distribution = 'force';
SET hardcharger.race_delay_ms = -1;
EXPLAIN DISTRIBUTED SELECT sensor, count(*) FROM readings GROUP BY sensor;
CREATE TABLE totals AS SELECT sensor, count(*) AS n FROM readings GROUP BY sensor;
SET hardcharger.distribution = 'auto';
SET hardcharger.race_delay_ms = 1000;
SELECT sensor, n FROM totals ORDER BY sensor;
```

Look for `would_distribute` in the plan. Switch back to automatic planning
before reading the four-row summary because that scan has too little work to
split. Each sensor should have 750,000 readings. The tables remain visible
from every node.

## Upgrade or remove

Use `helm upgrade` with the same release name, namespace and quickstart
settings. Helm looks up the existing Secrets and preserves the generated
credentials. Restrict access to the namespace's Secrets and Helm release
records. Rendering the chart offline generates fresh credentials.

The StatefulSets retain their volume claims after `helm uninstall`. Removing
the release also removes the generated Secrets. A new installation stops
if it finds either old claim without the matching quickstart Secret.
Restore that Secret to reuse the data or choose a new release name to
start with fresh volumes. To discard the entire demo, including the
data, stop the port forward and delete the dedicated namespace.

```bash
helm uninstall lake --namespace hc-demo
kubectl delete namespace hc-demo
```
