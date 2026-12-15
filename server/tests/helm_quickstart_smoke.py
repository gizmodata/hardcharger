"""Live Helm quickstart check. Run explicitly with Python, kind, kubectl and Helm.

Only a fresh disposable kind cluster is used. KUBECONFIG points at a temporary
file even while kind creates and deletes the cluster. Nothing needs an existing
Kubernetes context. The chart's server image must already be published.
"""

import base64
import json
import os
import pathlib
import secrets
import subprocess
import tempfile
import time


CHART = pathlib.Path(__file__).resolve().parents[2] / "helm" / "hardcharger"


def exercise(*, directory):
    name = "hc-quickstart-" + secrets.token_hex(nbytes=5)
    config = str(object=directory / "kubeconfig")
    env = dict(os.environ, KUBECONFIG=config)

    def run(*args, stdin="", timeout=120):
        result = subprocess.run(args=args, input=stdin, env=env, text=True, capture_output=True, timeout=timeout)
        if result.returncode:
            # Commands can handle credentials. Keep their inputs and replies private.
            raise RuntimeError(f"{args[0]} {args[1]} exited with status {result.returncode}")
        return result.stdout.strip()

    def query(*, pod, sql, password=None):
        login = ('IFS= read -r HARDCHARGER_PASSWORD; export HARDCHARGER_PASSWORD; user=qs_reader'
                 if password else 'export HARDCHARGER_PASSWORD="$HARDCHARGER_ADMIN_PASSWORD"; user="$HARDCHARGER_ADMIN_USERNAME"')
        command = login + '; hardcharger --no-tls --host 127.0.0.1 --port "$HARDCHARGER_PORT" ' \
                          '--username "$user" -q --csv --no-header --bail'
        return run("kubectl", "exec", "-i", f"lake-hardcharger-{pod}", "-c", "hardcharger", "--",
                   "/bin/bash", "-ec", command, stdin=(password + "\n" if password else "") + sql + ";\n")

    def check_distributed(*, pod, marker):
        count = query(pod=pod, sql=f"""
            SELECT count(*) FROM hardcharger_live_queries()
            WHERE sql_text LIKE '%{marker}%' AND status = 'success'
              AND (distribution::JSON->>'nodes')::INT = 3
        """)
        if count != "1":
            raise RuntimeError(f"SQL Monitor did not confirm three nodes for {marker}")

    def credentials():
        result = run("kubectl", "get", "secret", "lake-hc-quickstart", "lake-hardcharger-auth", "-o", "json")
        return {item["metadata"]["name"]: item["data"] for item in json.loads(s=result)["items"]}

    def check_logs(*, stored, output):
        sensitive = [base64.b64decode(s=data).decode(encoding="utf-8")
                     for entries in stored.values() for data in entries.values()]
        for pod in ("lake-hc-s3-0", "lake-hc-pg-0", "lake-hardcharger-0", "lake-hardcharger-1", "lake-hardcharger-2"):
            output += run("kubectl", "logs", pod, "--all-containers")
        if any(value in output for value in sensitive):
            raise RuntimeError("Generated credential appeared in Helm output or container logs")

    image = os.environ.get("HARDCHARGER_TEST_KIND_IMAGE")
    options = ["--image", image] if image else []
    try:
        run("kind", "create", "cluster", "--name", name, "--kubeconfig", config, *options, "--wait", "180s", timeout=300)
        # Simulate each surviving claim independently. Leave these unprovisioned claims in
        # other namespaces so they must not block the real install of lake below.
        for service in ("pg", "s3"):
            namespace = f"retained-{service}"
            claim = f"data-lake-hc-{service}-0"
            run("kubectl", "create", "namespace", namespace)
            run("kubectl", "create", "-n", namespace, "-f", "-", stdin=json.dumps(obj={
                "apiVersion": "v1", "kind": "PersistentVolumeClaim", "metadata": {"name": claim},
                "spec": {"storageClassName": "", "accessModes": ["ReadWriteOnce"],
                         "resources": {"requests": {"storage": "1Mi"}}},
            }))
            preview = ["helm", "install", "lake", str(object=CHART), "-n", namespace, "--dry-run=server"]
            run(*preview)  # quickstart disabled
            result = subprocess.run(args=[*preview, "--set", "quickstart.enabled=true"], env=env,
                                    text=True, capture_output=True, timeout=120)
            if not result.returncode or f"claim {claim} exists without Secret lake-hc-quickstart" not in result.stderr:
                raise RuntimeError(f"Quickstart did not diagnose the retained {service} claim")

        chart = ["lake", str(object=CHART), "--set", "quickstart.enabled=true", "--wait", "--timeout", "6m"]
        output = run("helm", "install", *chart, timeout=400)
        output += run("helm", "test", "lake", timeout=360)
        before = credentials()
        if not before or query(pod=0, sql="SELECT current_database()") != "lake":
            raise RuntimeError("Missing credentials or default lake")

        password = secrets.token_hex(nbytes=24)
        query(pod=0, sql=f"CREATE USER qs_reader WITH PASSWORD '{password}'")
        # Each server polls for grants. Wait for the peer to see this change
        # before attempting a login, without generating failed sign-ins.
        version = int(query(pod=0, sql="SELECT rbac_store_data_version FROM hardcharger_server_info()"))
        deadline = time.monotonic() + 30
        while int(query(pod=2, sql="SELECT rbac_loaded_data_version FROM hardcharger_server_info()")) < version:
            if time.monotonic() >= deadline:
                raise RuntimeError("Peer did not refresh its access-control snapshot")
            time.sleep(0.3)
        if query(pod=2, password=password, sql="SELECT 1") != "1":
            raise RuntimeError("New account could not sign in on a peer")
        # Three writes produce separate data files for the distributed scans.
        query(pod=0, sql="CREATE TABLE source AS SELECT range i, (range % 4)::INTEGER grp FROM range(1000000)")
        for offset in (1_000_000, 2_000_000):
            query(pod=0, sql=f"INSERT INTO source (i, grp) SELECT range + {offset}, range % 4 FROM range(1000000)")
        force = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
        summary = "SELECT grp, count(*) AS n FROM source GROUP BY grp"
        query(pod=0, sql=force + "CREATE TABLE grouped AS " + summary)
        check_distributed(pod=0, marker="CREATE TABLE grouped")
        expected = [f"{group},750000" for group in range(4)]
        # The CLI acknowledges each SET with an OK line before the CSV rows.
        result = query(pod=1, sql=force + summary + " ORDER BY grp")
        if [line for line in result.splitlines() if line != "OK"] != expected:
            raise RuntimeError("Distributed GROUP BY returned incorrect counts")
        check_distributed(pod=1, marker="FROM source GROUP BY")

        output += run("helm", "upgrade", *chart, timeout=400)
        if credentials() != before:
            raise RuntimeError("Upgrade changed generated credentials")
        if query(pod=2, sql="SELECT * FROM grouped ORDER BY grp").splitlines() != expected:
            raise RuntimeError("The shared CTAS result did not survive the upgrade")
        check_logs(stored=before, output=output)
        print("Helm test, cross-node sign-in, distributed CTAS, GROUP BY, upgrade and log checks passed.")
    finally:
        run("kind", "delete", "cluster", "--name", name, "--kubeconfig", config)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="hardcharger-quickstart-") as work:
        exercise(directory=pathlib.Path(work))
