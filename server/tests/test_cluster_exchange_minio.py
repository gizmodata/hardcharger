"""The object-storage exchange against a real S3 API (an S3 gateway in Docker, two CPUs; the file and fixture keep
MinIO's name, which they were written against): the servers' own S3 secret is the
only credential, the objects are read by byte range, the statement's prefix is gone afterwards, and no statement
(the administrator's included) can read or list the location."""

import secrets
import shutil
import subprocess
import time
import urllib.request
import uuid

import pytest

from conftest import TIMEOUT_SCALE, free_port

from test_cluster import alive_names, eventually, pki, start_node  # noqa: F401
from test_cluster_exchange_net import run

# The S3 gateway the DuckLake suites use (docker-compose.yml), at the same version: MinIO's images are gone
# (minio/minio no longer exists on Docker Hub, and quay.io/minio/minio has no release tags).
IMAGE = "versity/versitygw:v1.8.0"
BUCKET = "hc-exchange"

pytestmark = [pytest.mark.services, pytest.mark.skipif(shutil.which("docker") is None, reason="needs Docker")]


@pytest.fixture
def minio():
    # Pulled when missing (CI's runners start without it), with retries: 2, 4, 8 s apart.
    for wait in (2, 4, 8, None):
        if subprocess.run(["docker", "image", "inspect", IMAGE], capture_output=True).returncode == 0:
            break
        pulled = subprocess.run(["docker", "pull", IMAGE], capture_output=True, text=True, timeout=600)
        if pulled.returncode == 0:
            break
        if wait is None:
            pytest.fail(f"needs the {IMAGE} image, and docker pull failed: {pulled.stderr[-500:]}")
        time.sleep(wait)
    port = free_port()
    user, password = "hc" + secrets.token_hex(8), secrets.token_hex(20)
    name = f"hc-objx-s3-{uuid.uuid4().hex[:8]}"
    # The posix backend serves the directories under /data as buckets, an object as a file.
    subprocess.run(["docker", "run", "-d", "--rm", "--name", name, "--cpus", "2", "-p", f"127.0.0.1:{port}:9000",
                    "-e", f"ROOT_ACCESS_KEY={user}", "-e", f"ROOT_SECRET_KEY={password}", "--tmpfs", "/data",
                    "--entrypoint", "sh", IMAGE, "-c",
                    f"mkdir -p /data/{BUCKET} && exec versitygw --port :9000 --health /health posix /data"],
                   check=True, capture_output=True)
    try:
        def ready():
            try:
                return urllib.request.urlopen(f"http://127.0.0.1:{port}/health", timeout=2).status == 200
            except OSError:
                return False
        assert eventually(check=ready, timeout=30), "the S3 gateway did not start"
        gateway = {"port": port, "user": user, "password": password, "name": name}
        # objects() sees an object (its "nothing is left" is not for want of looking).
        plant = f"mkdir -p /data/{BUCKET}/exchange/probe && echo x > /data/{BUCKET}/exchange/probe/o"
        subprocess.run(["docker", "exec", name, "sh", "-c", plant], check=True, capture_output=True)
        assert objects(gateway) == ["exchange/probe/o"], objects(gateway)
        subprocess.run(["docker", "exec", name, "rm", "-r", f"/data/{BUCKET}/exchange"], check=True, capture_output=True)
        assert objects(gateway) == []
        yield gateway
    finally:
        subprocess.run(["docker", "rm", "-f", name], capture_output=True)


def objects(minio, prefix="exchange") -> list[str]:
    out = subprocess.run(["docker", "exec", minio["name"], "sh", "-c", f"cd /data/{BUCKET} && find {prefix} -type f 2>/dev/null"],
                         capture_output=True, text=True).stdout
    return sorted(line for line in out.splitlines() if line)


def test_exchange_through_minio_equals_one_node_and_leaves_nothing(launcher, pki, minio):
    secret = (f"CREATE SECRET hc_exchange (TYPE s3, KEY_ID '{minio['user']}', SECRET '{minio['password']}', "
              f"ENDPOINT '127.0.0.1:{minio['port']}', URL_STYLE 'path', USE_SSL false, REGION 'us-east-1', "
              f"SCOPE 's3://{BUCKET}/exchange')")
    location = f"s3://{BUCKET}/exchange"
    cluster_id = str(uuid.uuid4())
    ports = [free_port() for _ in range(3)]
    names = ["node-a", "node-b", "node-c"]
    nodes = [start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name=name, cluster_port=port,
                        peers=[f"https://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--cluster-exchange-mode", "object_store", "--cluster-exchange-location", location,
                              "--cluster-exchange-object-wait-seconds", "60",
                              "--init-sql-commands", f"SET threads=2; INSTALL httpfs; LOAD httpfs; {secret}"])
             for name, port in zip(names, ports)]
    assert eventually(check=lambda: all(alive_names(node=n) == set(names) for n in nodes), timeout=30)
    session = nodes[0].running.admin()
    n = 1_000_000
    producer = f"SELECT i AS k, i % 509 AS g, 'v' || i AS s FROM range({{task}}, {n}, {{tasks}}) t(i)"
    began = time.monotonic()
    rows = run(session=session, producer=producer, keys="g",
               consumer="SELECT g, count(*) AS n, sum(k) AS total, sum(length(s)) AS chars FROM {exchange} GROUP BY g")
    seconds = time.monotonic() - began
    expected = {r["g"]: r for r in session.rows(
        sql=f"SELECT i % 509 AS g, count(*) AS n, sum(i) AS total, sum(length('v' || i)) AS chars FROM range({n}) t(i) GROUP BY g")}
    got = {}
    for r in rows:
        assert r["g"] not in got
        got[r["g"]] = r
    assert set(got) == set(expected)
    for g, e in expected.items():
        assert (got[g]["n"], int(got[g]["total"]), int(got[g]["chars"])) == (e["n"], int(e["total"]), int(e["chars"])), g
    record = [r for r in nodes[0].running.log_records() if r.get("message") == "exchange run"][-1]
    assert record["mode"] == "object_store" and record["error"] == "", record
    print(f"\nMinIO exchange: {n} rows, 3 tasks x 3 consumers, {seconds:.2f} s end to end ({record['duration_ms']} ms in the run)")
    # The statement's objects are gone.
    assert objects(minio) == [], objects(minio)
    # No statement reaches the location, though the servers hold a secret for it.
    for sql in (f"SELECT * FROM glob('{location}/**')", f"SELECT * FROM read_blob('{location}/hcx-0-x/x0/manifest.json')",
                f"COPY (SELECT 1 AS x) TO '{location}/planted.parquet'"):
        error = session.error(sql=sql)
        assert "internal to the cluster" in error["detail"], (sql, error)
    # The secret's value appears in no log line.
    for node in nodes:
        assert minio["password"] not in node.running.log()


# Serial: under ThreadSanitizer its coordinator grows to ~10 GB (about 400 MB natively) and, next to
# other clusters, left the runner without memory; alone it takes seconds on a native build.
@pytest.mark.serial
@pytest.mark.test_hooks
def test_a_placed_plans_exchanges_through_minio_equal_one_node_and_leave_nothing(launcher, minio):
    """The plan-based planner's hash and broadcast exchanges through a real S3 API: each node's task writes one
    object per exchange, the statement's prefix is gone afterwards. The nodes plan as for tables 1000 times
    larger (PLAN_AS_LARGE): at SF1 an exchange through object storage, which costs each stage reading it a
    manifest poll, does not pay for itself against gathering orders, while at the size it stands for it does."""
    import cluster_harness as h

    h.assert_test_hooks()

    secret = (f"CREATE SECRET hc_exchange (TYPE s3, KEY_ID '{minio['user']}', SECRET '{minio['password']}', "
              f"ENDPOINT '127.0.0.1:{minio['port']}', URL_STYLE 'path', USE_SSL false, REGION 'us-east-1', "
              f"SCOPE 's3://{BUCKET}/exchange')")
    data = h.tpch_data(scale=1, files=32)
    cluster_id = str(uuid.uuid4())
    ports = [free_port() for _ in range(3)]
    names = ["node-a", "node-b", "node-c"]
    nodes = [start_node(launcher=launcher, cluster_id=cluster_id, node_name=name, cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--cluster-exchange-mode", "object_store", "--cluster-exchange-location", f"s3://{BUCKET}/exchange",
                              "--cluster-exchange-object-wait-seconds", "60", "--memory-limit", "2GiB",
                              "--init-sql-commands", f"SET threads=2; INSTALL httpfs; LOAD httpfs; {secret}"], env=h.PLAN_AS_LARGE)
             for name, port in zip(names, ports)]
    assert eventually(check=lambda: all(alive_names(node=n) == set(names) for n in nodes), timeout=30)
    cluster = h.Cluster(nodes)
    h.attach_data(cluster, data, "lake")
    session = nodes[0].running.admin()
    session.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false")
    session.execute(sql="CREATE OR REPLACE TABLE wanted AS SELECT i AS k, i % 7 AS grp FROM range(1, 150001) r(i) WHERE i % 3 = 1")
    for sql, moves in [
        ("SELECT l_orderkey, count(*) AS n, sum(l_quantity) AS quantity FROM lineitem GROUP BY l_orderkey "
         "ORDER BY n DESC, quantity DESC, l_orderkey LIMIT 10", "-> hash"),
        ("SELECT w.grp, count(*) AS n, sum(o_totalprice) AS total FROM orders JOIN wanted w ON o_custkey = w.k "
         "GROUP BY w.grp ORDER BY w.grp", "-> broadcast"),
    ]:
        session.execute(sql="SET hardcharger.distribution = 'off'")
        expected, _, _ = h.run(session, sql)
        session.execute(sql="SET hardcharger.distribution = 'force'")
        plan = h.explain(session, sql)
        assert moves in plan["placement"], plan["placement"]
        assert "hardcharger_exchange_scan(''xpo-" in plan["merge_sql"], plan["merge_sql"][:300]
        actual, _, _ = h.run(session, sql)
        assert actual.to_pylist() == expected.to_pylist() and expected.num_rows > 0
        assert eventually(check=lambda: objects(minio) == [], timeout=10), objects(minio)
    for node in nodes:
        assert not [r for r in node.running.log_records() if r.get("message") == "exchange connection up"]
        assert minio["password"] not in node.running.log()


@pytest.mark.skipif(not __import__("os").environ.get("HC_OBJX_BENCH"), reason="set HC_OBJX_BENCH=1")
def test_bench_direct_against_object_storage(launcher, pki, minio, tmp_path):
    """Laptop numbers: per-statement overhead (a small exchange) and throughput (a large one) of direct mode, a
    local directory and MinIO."""
    import statistics
    secret = (f"CREATE SECRET hc_exchange (TYPE s3, KEY_ID '{minio['user']}', SECRET '{minio['password']}', "
              f"ENDPOINT '127.0.0.1:{minio['port']}', URL_STYLE 'path', USE_SSL false, REGION 'us-east-1')")
    setups = {"direct": ("direct", str(tmp_path / "unused")), "local": ("object_store", str(tmp_path / "x")),
              "minio": ("object_store", f"s3://{BUCKET}/exchange")}
    report = []
    for label, (mode, location) in setups.items():
        cluster_id = str(uuid.uuid4())
        ports = [free_port() for _ in range(3)]
        names = ["node-a", "node-b", "node-c"]
        nodes = [start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name=name, cluster_port=port,
                            peers=[f"https://127.0.0.1:{p}" for p in ports if p != port],
                            args=["--cluster-exchange-mode", mode, "--cluster-exchange-location", location,
                                  "--init-sql-commands", f"SET threads=2; INSTALL httpfs; LOAD httpfs; {secret}"])
                 for name, port in zip(names, ports)]
        assert eventually(check=lambda: all(alive_names(node=n) == set(names) for n in nodes), timeout=30)
        session = nodes[0].running.admin()
        for rows in (30_000, 6_000_000):
            # direct: every node runs the whole producer; object_store: one task per node over a third each.
            producer = (f"SELECT i AS k, i % 1009 AS g, (i * 7)::DECIMAL(15,2) AS p, 'c' || (i % 977) AS s "
                        f"FROM range({{task}}, {rows}, {{tasks}}) t(i)" if mode != "direct" else
                        f"SELECT i AS k, i % 1009 AS g, (i * 7)::DECIMAL(15,2) AS p, 'c' || (i % 977) AS s "
                        f"FROM range({rows // 3}) t(i)")
            times = []
            for _ in range(6):
                began = time.monotonic()
                got = run(session=session, producer=producer, keys="g", consumer="SELECT count(*) AS n FROM {exchange}")
                times.append(time.monotonic() - began)
                assert sum(r["n"] for r in got) in (rows, rows // 3 * 3)
            median = statistics.median(times[1:])
            report.append(f"{label:7s} {rows:>9,} rows: median {median * 1000:7.0f} ms, {rows / median / 1e6:6.1f} M rows/s")
        for node in nodes:
            node.running.process.kill()
    print("\n" + "\n".join(report))
