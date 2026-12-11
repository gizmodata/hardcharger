"""What rows may be sent between the nodes by, and what a stage may filter by: outer-join keys,
collations, pushed conjuncts, repeated files, BLOB columns, and types that do not cross whole."""

import duckdb
import pytest

import cluster_harness as h
from test_cluster_regressions import aggregate_cluster
from test_cluster_scales import explain, same_as_one_node
from test_cluster_tpcds import run_query

FORCE = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"


@pytest.fixture
def three(launcher):
    # Small tables whose rows must cross an exchange: planned as large ones would be.
    nodes = aggregate_cluster(launcher=launcher, count=3, env=h.PLAN_AS_LARGE)
    client = nodes[0].running.admin()
    yield nodes, client
    client.close()
    client.client.close()


def joined(tmp_path, struct=False):
    """Facts 0..79999 (key = i % 20000, c = i % 7, skey 'K..'/'k..'), dims 0..19999, small 0..6."""
    d = tmp_path / "j"
    d.mkdir()
    con = duckdb.connect()
    extra = "{'attr': (range + 1) % 10} AS d" if struct else "0 AS unused"
    for f in range(4):
        con.execute(f"COPY (SELECT range AS i, range % 20000 AS key, range % 7 AS c, "
                    f"CASE WHEN range % 2 = 0 THEN 'K' ELSE 'k' END || (range % 20000) AS skey, encode('b' || (range % 5)) AS payload, "
                    f"{extra} FROM range({f * 20000}, {(f + 1) * 20000})) TO '{d / f'fact-{f}.parquet'}' (FORMAT parquet)")
    for f in range(2):
        con.execute(f"COPY (SELECT range AS key, range % 10 AS attr, range % 3 AS c, 'k' || range AS skey "
                    f"FROM range({f * 10000}, {(f + 1) * 10000})) TO '{d / f'dim-{f}.parquet'}' (FORMAT parquet)")
    con.execute(f"COPY (SELECT range AS z FROM range(7)) TO '{d / 'small.parquet'}' (FORMAT parquet)")
    return str(d / "fact-*.parquet"), str(d / "dim-*.parquet"), str(d / "small.parquet")


def exchanged(document) -> bool:
    """Whether a stage of the statement sent its rows between the nodes."""
    return "exchange" in [stage["kind"] for stage in document["distribution"]["stages"]]


def one_node(client, sql):
    client.execute(sql="SET hardcharger.distribution='off'")
    expected, _ = run_query(session=client, sql=sql)
    return expected


def test_an_outer_joins_on_gives_no_exchange_key(three, tmp_path):
    """f.c = d.c in the LEFT JOIN's ON decides whether s matches, not whether the row stays:
    it may neither say where a row goes nor drop one."""
    _, client = three
    facts, dims, small = joined(tmp_path)
    for where, rows in (("WHERE d.attr < 4", 32000), ("", 80000)):
        sql = (f"SELECT count(*) AS n, count(s.z) AS matched FROM read_parquet('{facts}') f "
               f"JOIN read_parquet('{dims}') d ON f.key = d.key "
               f"LEFT JOIN read_parquet('{small}') s ON s.z = f.c AND f.c = d.c {where}")
        assert one_node(client, sql).column("n")[0].as_py() == rows
        for bloom in ("true", "false"):
            assert same_as_one_node(client, sql, FORCE + f"; SET hardcharger.exchange_bloom={bloom}").get("distribution")


def test_a_conjunct_is_pushed_only_to_the_leaf_it_names(three, tmp_path):
    """facts has a STRUCT column d with a field attr: d.attr in the WHERE is the dims' column,
    which over the facts alone would bind as f.d.attr."""
    _, client = three
    facts, dims, _ = joined(tmp_path, struct=True)
    sql = (f"SELECT count(*) AS n FROM read_parquet('{facts}') f JOIN read_parquet('{dims}') d ON f.key = d.key "
           f"WHERE d.attr = 3 AND f.c < 5")
    assert one_node(client, sql).column("n")[0].as_py() > 0
    for bloom in ("true", "false"):
        assert same_as_one_node(client, sql, FORCE + f"; SET hardcharger.exchange_bloom={bloom}").get("distribution")
    # Unqualified names go to the one leaf they bind on: attr (the dims' column, not the
    # facts' d.attr) and i (the facts').
    both = (f"SELECT count(*) AS n FROM read_parquet('{facts}') f JOIN read_parquet('{dims}') d ON f.key = d.key "
            f"WHERE attr = 3 AND f.c < 5 AND i % 2 = 1")
    assert one_node(client, both).column("n")[0].as_py() > 0
    for bloom in ("true", "false"):
        assert same_as_one_node(client, both, FORCE + f"; SET hardcharger.exchange_bloom={bloom}").get("distribution")


def test_text_keys_under_a_default_collation_meet_as_one_node_joins_them(three, tmp_path):
    """'K1' = 'k1' under NOCASE: the rows of both spellings meet across the nodes too, in a join,
    a grouping and a DISTINCT (by their bytes, half the facts would find no dim)."""
    _, client = three
    facts, dims, _ = joined(tmp_path)
    sql = f"SELECT count(*) AS n FROM read_parquet('{facts}') f JOIN read_parquet('{dims}') d ON f.skey = d.skey WHERE d.attr < 4"
    statements = [sql,
                  f"SELECT count(*) AS n FROM (SELECT skey, count(*) AS c FROM read_parquet('{facts}') GROUP BY skey)",
                  f"SELECT count(DISTINCT skey) AS n, count(*) AS m FROM read_parquet('{facts}')",
                  f"SELECT count(*) AS n FROM read_parquet('{facts}') f WHERE f.skey IN (SELECT skey FROM read_parquet('{dims}') WHERE attr < 4)",
                  f"SELECT count(*) AS n FROM read_parquet('{facts}') f WHERE f.skey = 'K17'"]
    client.execute(sql="SET default_collation='nocase'")
    try:
        assert [one_node(client, one).column("n")[0].as_py() for one in statements] == [32000, 20000, 20000, 32000, 4]
        for one in statements:
            assert same_as_one_node(client, one, FORCE).get("distribution"), one
        # An ordered aggregate is finished where all of a group's rows are.
        ordered = (f"SELECT count(*) AS n, sum(len(l)) AS m, max(len(l)) AS most FROM "
                   f"(SELECT skey, list(i ORDER BY i) AS l FROM read_parquet('{facts}') GROUP BY skey)")
        assert one_node(client, ordered).to_pylist() == [{"n": 20000, "m": 80000, "most": 4}]
        assert same_as_one_node(client, ordered, FORCE).get("distribution")
    finally:
        client.execute(sql="RESET default_collation")
    # Without it, text keys meet by their bytes.
    assert one_node(client, sql).column("n")[0].as_py() == 16000
    assert same_as_one_node(client, sql, FORCE).get("distribution")
    # Without it the rows of a key go to the node its bytes name.
    assert exchanged(same_as_one_node(client, ordered, FORCE))


def test_a_file_listed_more_than_once_is_counted_as_often(three, tmp_path):
    _, client = three
    p, c = tmp_path / "f0.parquet", tmp_path / "f0.csv"
    con = duckdb.connect()
    con.execute(f"COPY (SELECT range AS i FROM range(300000)) TO '{p}' (FORMAT parquet, ROW_GROUP_SIZE 10000)")
    con.execute(f"COPY (SELECT range AS i FROM range(300000)) TO '{c}' (FORMAT csv)")
    q, d = tmp_path / "f1.parquet", tmp_path / "f1.csv"
    con.execute(f"COPY (SELECT range AS i FROM range(300000, 400000)) TO '{q}' (FORMAT parquet, ROW_GROUP_SIZE 10000)")
    con.execute(f"COPY (SELECT range AS i FROM range(300000, 400000)) TO '{d}' (FORMAT csv)")
    for times in (2, 3):
        for reader, path, other in (("read_parquet", p, q), ("read_csv", c, d)):
            # Beside another file the list is shared out over the nodes, every copy to one of them.
            listed = ", ".join([repr(str(path))] * times + [repr(str(other))])
            sql = f"SELECT count(*) AS n, sum(i) AS s, count(DISTINCT i) AS u FROM {reader}([{listed}])"
            assert one_node(client, sql).column("n")[0].as_py() == 300000 * times + 100000
            assert same_as_one_node(client, sql, FORCE).get("distribution"), sql
            # One file, however often: one node reads it as often.
            alone = f"SELECT count(*) AS n, sum(i) AS s, count(DISTINCT i) AS u FROM {reader}([{', '.join([repr(str(path))] * times)}])"
            assert one_node(client, alone).column("n")[0].as_py() == 300000 * times
            same_as_one_node(client, alone, "SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1")


@pytest.mark.test_hooks
def test_an_exchange_carries_blob_columns(three, tmp_path):
    """Arrow has no take kernel for binary_view, which BLOB columns arrive as."""
    h.assert_test_hooks()
    _, client = three
    facts, dims, _ = joined(tmp_path)
    sql = (f"SELECT f.payload, count(*) AS n, max(d.skey) AS top FROM read_parquet('{facts}') f "
           f"JOIN read_parquet('{dims}') d ON f.key = d.key WHERE d.attr < 4 GROUP BY f.payload ORDER BY f.payload")
    for bloom in ("true", "false"):
        assert same_as_one_node(client, sql, FORCE + f"; SET hardcharger.exchange_bloom={bloom}").get("distribution")
    # And as rows sent to the node of their key: an ordered aggregate is finished where all of a
    # group's rows are (the plan waits for the groups' count, which decides where that is).
    ordered = (f"SELECT c, count(*) AS n, min(payload) AS low, list(payload ORDER BY i)[1:3] AS firsts "
               f"FROM read_parquet('{facts}') GROUP BY c ORDER BY c")
    assert exchanged(same_as_one_node(client, ordered, FORCE + "; SET hardcharger.ndv_background=false"))


def assert_local_fallback(client, sql, reason):
    client.execute(sql=FORCE)
    plan = explain(client=client, sql=sql)
    assert plan["eligible"] == "false" and reason in plan["reason"], plan
    assert reason in client.error(sql=sql)["detail"]
    document = same_as_one_node(client=client, sql=sql, settings="SET hardcharger.distribution='auto'")
    assert not document.get("distribution"), document


def test_an_exchange_preserves_parquet_union_field_names(three, tmp_path):
    _, client = three
    with duckdb.connect() as con:
        for index in range(4):
            con.execute(f"COPY (SELECT i, union_value(a := i % 3) AS u "
                        f"FROM range({index * 100}, {(index + 1) * 100}) r(i)) TO '{tmp_path / f'u{index}.parquet'}'")
    source = f"read_parquet('{tmp_path}/u*.parquet')"
    # Cast after the grouping, the value itself, a maximum of it: the value would cross between
    # nodes. A client-side Arrow schema alone masks this error because it also calls the unnamed
    # Parquet tag "element1".
    grouped = f"SELECT u::VARCHAR AS u_text, count(*) AS n FROM {source} GROUP BY u ORDER BY u_text"
    assert_local_fallback(client=client, sql=grouped, reason="unnamed STRUCT field")
    assert_local_fallback(client=client, sql=f"SELECT i, u FROM {source} WHERE i % 50 = 0", reason="unnamed STRUCT field")
    assert_local_fallback(client=client, sql=f"SELECT max(u)::VARCHAR AS top FROM {source}", reason="unnamed STRUCT field")
    # The same files are still shared out when each task finishes the cast, under a join too.
    safe = f"SELECT i, u::VARCHAR AS u_text FROM {source} ORDER BY i"
    assert same_as_one_node(client=client, sql=safe, settings=FORCE).get("distribution")
    joined_cast = f"SELECT f.i, f.u::VARCHAR AS u FROM {source} f JOIN {source} d ON f.i=d.i ORDER BY f.i"
    assert same_as_one_node(client=client, sql=joined_cast, settings=FORCE).get("distribution")


def test_timetz_offsets_survive_grouping_and_materialized_stages(three, tmp_path):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=2000)
    key = "CASE i % 3 WHEN 0 THEN TIMETZ '10:30:00+03' WHEN 1 THEN TIMETZ '10:30:00-04' END"
    source = f"read_parquet('{files}')"
    grouped = f"SELECT ({key})::VARCHAR AS t, count(*) AS n FROM {source} GROUP BY {key} ORDER BY t"
    assert_local_fallback(client=client, sql=grouped, reason="TIMETZ offset")
    assert_local_fallback(client=client, sql=f"SELECT max({key})::VARCHAR AS top, min({key})::VARCHAR AS low FROM {source}", reason="TIMETZ offset")
    assert_local_fallback(client=client, sql=f"SELECT i, [{key}] AS times FROM {source} WHERE i % 500 = 0", reason="TIMETZ offset")
    # Shared out where each task finishes the cast: before a LIMIT, and before a grouping by the text.
    safe = f"SELECT i, ({key})::VARCHAR AS t FROM {source} ORDER BY i LIMIT 3"
    assert same_as_one_node(client=client, sql=safe, settings=FORCE).get("distribution")
    nested = (f"WITH times AS (SELECT i, [{key}] AS times FROM {source}) "
              "SELECT times[1]::VARCHAR AS t, count(*) AS n FROM times GROUP BY t ORDER BY t")
    assert same_as_one_node(client=client, sql=nested, settings=FORCE).get("distribution")


def test_bit_values_survive_grouping_and_projection(three, tmp_path):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=2000)
    source = f"read_parquet('{files}')"
    key = "(g % 3)::BIT"
    grouped = f"SELECT {key} AS key, octet_length({key}) AS bytes, count(*) AS n FROM {source} GROUP BY ALL ORDER BY n DESC, key"
    assert_local_fallback(client=client, sql=grouped, reason="BIT value")
    assert_local_fallback(client=client, sql=f"SELECT max({key}) AS top, min({key}) AS low FROM {source}", reason="BIT value")
    assert_local_fallback(client=client, sql=f"SELECT i, [{key}] AS bits FROM {source} WHERE i % 500 = 0", reason="BIT value")
    # Shared out where each task finishes with the value: its text, or a count of its bits.
    for safe in (f"SELECT ({key})::VARCHAR AS t, count(*) AS n FROM {source} GROUP BY ALL ORDER BY t",
                 f"SELECT bit_count({key}) AS ones, count(*) AS n FROM {source} GROUP BY ALL ORDER BY ones"):
        assert same_as_one_node(client=client, sql=safe, settings=FORCE).get("distribution"), safe


@pytest.mark.test_hooks
def test_an_upper_case_cluster_id_exchanges_over_tls(launcher, tmp_path):
    """A cluster_id written in upper case (macOS uuidgen prints it so), in the configuration and in
    the node certificates: the nodes exchange rows over TLS. (The exchange compared the certificate's
    cluster, read in lower case, with the configured one as written, and refused every peer.)"""
    import uuid

    from conftest import free_port
    from test_cluster import ClusterPki, alive_names, eventually, start_node

    cluster_id = str(uuid.uuid4()).upper()
    (tmp_path / "pki").mkdir()
    pki = ClusterPki(directory=tmp_path / "pki")
    ports = {name: free_port() for name in ("node-a", "node-b", "node-c")}
    nodes = [start_node(launcher=launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=port,
                        peers=[f"https://127.0.0.1:{p}" for other, p in ports.items() if other != name],
                        env=h.PLAN_AS_LARGE, args=["--init-sql-commands", "SET threads=2"])
             for name, port in ports.items()]
    assert eventually(check=lambda: all(alive_names(node=node) == set(ports) for node in nodes), timeout=30)
    client = nodes[0].running.admin()
    try:
        facts, _, _ = joined(tmp_path=tmp_path)
        ordered = (f"SELECT count(*) AS n, sum(len(l)) AS m, max(len(l)) AS most FROM "
                   f"(SELECT skey, list(i ORDER BY i) AS l FROM read_parquet('{facts}') GROUP BY skey)")
        assert exchanged(same_as_one_node(client, ordered, FORCE))
        assert not any("does not name node" in str(record.get("error", "")) + str(record.get("message", ""))
                       for node in nodes for record in node.running.log_records())
    finally:
        client.close()
        client.client.close()
