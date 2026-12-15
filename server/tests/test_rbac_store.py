"""The grant store: replicas writing at once on PostgreSQL, a restart, and connection
errors that never echo the connection string. (The DuckDB file store's own tests are in
test_rbac_duckdb_store.py.)"""

import subprocess
import threading
import time
import urllib.parse
from concurrent.futures import ThreadPoolExecutor

import psycopg
import pytest

from conftest import BASELINE_BUILT_IN, STOP_SIGNAL, TIMEOUT_SCALE, TSAN_EXTENSIONS, home_env
from rbac import ChargewireError, expect_allowed, rbac_env, start_rbac_server


@pytest.mark.parametrize(argnames="delayed", argvalues=["INSERT", "DELETE"])
def test_scoped_token_retries_cannot_leave_an_orphan(launcher, pg_store, delayed):
    uri = pg_store.new_database()
    first = start_rbac_server(launcher=launcher, store_uri=uri)
    first.admin().run(sql="CREATE USER ann")
    ann = first.user(name="ann")
    bot = first.client(token=ann.run(sql="CREATE SCOPED TOKEN parent ALLOW SELECT").to_pylist()[0]["token"])
    other = start_rbac_server(launcher=launcher, store_uri=uri).admin()
    mint = "CREATE SCOPED TOKEN child ALLOW SELECT"
    revoke = "DROP SCOPED TOKEN parent FOR USER ann"

    # Block just one row operation, after the replica has read its snapshot.
    # The other replica then commits the opposing operation first.
    with ThreadPoolExecutor(max_workers=1) as pool, psycopg.connect(conninfo=uri, autocommit=True) as db:
        db.execute(query="""
            CREATE FUNCTION delay_token() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN
                PERFORM pg_advisory_xact_lock(125);
                IF TG_OP = 'DELETE' THEN RETURN OLD; END IF;
                RETURN NEW;
            END $$
        """)
        db.execute(query=f"""CREATE TRIGGER delay_token BEFORE {delayed} ON hardcharger_rbac.scoped_tokens
                             FOR EACH ROW EXECUTE FUNCTION delay_token()""")
        with psycopg.connect(conninfo=uri) as blocker:
            blocker.execute(query="SELECT pg_advisory_xact_lock(125)")
            pending = (pool.submit(bot.run, sql=mint) if delayed == "INSERT"
                       else pool.submit(other.run, sql=revoke))
            deadline = time.monotonic() + 10 * TIMEOUT_SCALE
            while not db.execute(query="""
                SELECT EXISTS (SELECT 1 FROM pg_locks
                    WHERE database = (SELECT oid FROM pg_database WHERE datname = current_database())
                    AND locktype = 'advisory' AND objid = 125 AND NOT granted)
            """).fetchone()[0]:
                assert not pending.done() and time.monotonic() < deadline
                time.sleep(0.02)
            version = db.execute(query="SELECT value::bigint FROM hardcharger_rbac.meta "
                                       "WHERE key = 'data_version' FOR UPDATE NOWAIT").fetchone()[0]
            if delayed == "INSERT":
                other.run(sql=revoke)
            else:
                bot.run(sql=mint)
        if delayed == "INSERT":
            with pytest.raises(expected_exception=ChargewireError) as refused:
                pending.result(timeout=10 * TIMEOUT_SCALE)
            assert "revoked" in refused.value.detail
        else:
            pending.result(timeout=10 * TIMEOUT_SCALE)
        assert db.execute(query="SELECT count(*) FROM hardcharger_rbac.scoped_tokens").fetchone() == (0,)
        # A rejected mint must leave no change in the journal. A successful
        # mint followed by revocation must have exactly two committed entries.
        versions = db.execute(query="SELECT version FROM hardcharger_rbac.snapshot_changes "
                                    "WHERE version > %s ORDER BY version", params=(version,)).fetchall()
        assert versions == ([(version + 1,)] if delayed == "INSERT" else [(version + 1,), (version + 2,)])


def test_a_slow_writer_allows_a_revoke_and_rechecks_its_authority(launcher, pg_store):
    uri = pg_store.new_database()
    first, second = (start_rbac_server(launcher=launcher, store_uri=uri) for _ in range(2))
    setup, other = first.admin(), second.admin()
    setup.run(sql="CREATE USER ann")
    setup.run(sql="GRANT SYSTEM ADMIN TO ann")
    ann = first.user(name="ann")
    ann.run(sql="SET ROLE SYSTEM ADMIN")

    # Hold only the role INSERT. Regular snapshot reads on both replicas
    # can still finish, and the other writer touches a disjoint table.
    with ThreadPoolExecutor(max_workers=1) as pool, psycopg.connect(conninfo=uri, autocommit=True) as db:
        with psycopg.connect(conninfo=uri) as blocker:
            blocker.execute(query="LOCK TABLE hardcharger_rbac.roles IN SHARE MODE")
            create = pool.submit(ann.run, sql="CREATE ROLE delayed_role")
            deadline = time.monotonic() + 10 * TIMEOUT_SCALE
            while not db.execute(query="""
                SELECT EXISTS (SELECT 1 FROM pg_locks
                    WHERE database = (SELECT oid FROM pg_database WHERE datname = current_database())
                    AND relation = 'hardcharger_rbac.roles'::regclass AND NOT granted)
            """).fetchone()[0]:
                assert not create.done() and time.monotonic() < deadline
                time.sleep(0.02)
            # NOWAIT also makes this fail promptly against the old lock order.
            version = db.execute(query="SELECT value::bigint FROM hardcharger_rbac.meta "
                                       "WHERE key = 'data_version' FOR UPDATE NOWAIT").fetchone()[0]
            other.run(sql="REVOKE SYSTEM ADMIN FROM ann")
        with pytest.raises(expected_exception=ChargewireError) as refused:
            create.result(timeout=10 * TIMEOUT_SCALE)
        assert "no longer holds SYSTEM ADMIN" in refused.value.detail
        assert db.execute(query="SELECT name FROM hardcharger_rbac.roles WHERE name = 'delayed_role'").fetchall() == []
        assert db.execute(query="SELECT version FROM hardcharger_rbac.snapshot_changes WHERE version > %s",
                          params=(version,)).fetchall() == [(version + 1,)]
        assert db.execute(query="SELECT value::bigint FROM hardcharger_rbac.meta "
                                "WHERE key = 'data_version'").fetchone() == (version + 1,)


@pytest.mark.parametrize(argnames="suppress", argvalues=[False, True], ids=["error", "skipped"])
def test_a_failed_version_update_rolls_back_the_role_and_its_journal(launcher, pg_store, suppress):
    uri = pg_store.new_database()
    server = start_rbac_server(launcher=launcher, store_uri=uri)
    admin = server.admin()
    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        read_version = "SELECT value::bigint FROM hardcharger_rbac.meta WHERE key = 'data_version'"
        version = db.execute(query=read_version).fetchone()[0]
        # The final write must already see both the canonical row and the
        # matching journal entry, even though neither is committed yet.
        failure = "RETURN NULL" if suppress else "RAISE EXCEPTION 'refused final version update'"
        db.execute(query=f"""
            CREATE FUNCTION refuse_version() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN
                IF EXISTS (SELECT 1 FROM hardcharger_rbac.roles r
                           JOIN hardcharger_rbac.snapshot_changes c
                             ON c.changed_keys::jsonb -> 'roles' ? r.role_id
                           WHERE r.name = 'try_again' AND c.version = NEW.value::bigint)
                THEN {failure};
                END IF;
                RETURN NEW;
            END $$
        """)
        db.execute(query="""CREATE TRIGGER refuse_version BEFORE UPDATE ON hardcharger_rbac.meta
                            FOR EACH ROW WHEN (NEW.key = 'data_version') EXECUTE FUNCTION refuse_version()""")
        with pytest.raises(expected_exception=ChargewireError) as refused:
            admin.run(sql="CREATE ROLE try_again")
        reason = "did not advance the data version" if suppress else "refused final version update"
        assert reason in refused.value.detail
        assert db.execute(query=read_version).fetchone() == (version,)
        assert db.execute(query="SELECT name FROM hardcharger_rbac.roles WHERE name = 'try_again'").fetchall() == []
        assert db.execute(query="SELECT version FROM hardcharger_rbac.snapshot_changes WHERE version > %s",
                          params=(version,)).fetchall() == []
        db.execute(query="DROP TRIGGER refuse_version ON hardcharger_rbac.meta")
        admin.run(sql="CREATE ROLE try_again")
        assert db.execute(query=read_version).fetchone() == (version + 1,)
    server.running.stop()
    restarted = start_rbac_server(launcher=launcher, store_uri=uri)
    with pytest.raises(expected_exception=ChargewireError) as duplicate:
        restarted.admin().run(sql="CREATE ROLE try_again")
    assert "already exists" in duplicate.value.detail


def test_concurrent_writers_on_two_replicas_serialize(launcher, pg_store):
    uri = pg_store.new_database()
    first, second = (start_rbac_server(launcher=launcher, store_uri=uri) for _ in range(2))
    failures: list[str] = []

    def writer(server, prefix: str) -> None:
        admin = server.admin()
        for i in range(15):
            try:
                admin.run(sql=f"CREATE ROLE {prefix}{i}")
            except ChargewireError as error:
                failures.append(f"{prefix}{i}: {error}")

    threads = [threading.Thread(target=writer, args=(first, "a_role_")),
               threading.Thread(target=writer, args=(second, "b_role_"))]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert failures == []
    # Every role exists once: each is refused a second time, on either replica.
    admin = first.admin()
    for prefix in ("a_role_", "b_role_"):
        for i in range(15):
            with pytest.raises(ChargewireError) as raised:
                admin.run(sql=f"CREATE ROLE {prefix}{i}")
            assert "already exists" in raised.value.detail


def test_the_same_name_raced_from_two_replicas_is_created_once(launcher, pg_store):
    uri = pg_store.new_database()
    first, second = (start_rbac_server(launcher=launcher, store_uri=uri) for _ in range(2))
    admins = [first.admin(), second.admin()]
    for round_ in range(10):
        name = f"raced_{round_}"
        outcomes: list[bool] = []

        def create(admin) -> None:
            try:
                admin.run(sql=f"CREATE ROLE {name}")
                outcomes.append(True)
            except ChargewireError as error:
                assert "already exists" in error.detail, str(error)
                outcomes.append(False)

        threads = [threading.Thread(target=create, args=(admin,)) for admin in admins]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        assert sorted(outcomes) == [False, True], (name, outcomes)


def test_data_survives_a_restart(launcher, store):
    uri = store.new_database()
    server = start_rbac_server(launcher=launcher, store_uri=uri)
    admin = server.admin()
    for sql in ["CREATE TABLE orders (id INT, amount INT)", "CREATE USER joe WITH PASSWORD 'pw'",
                'CREATE ROLE "Data Team"', 'GRANT SELECT (id) ON orders TO "Data Team"', 'GRANT "Data Team" TO joe']:
        expect_allowed(client=admin, sql=sql)
    server.running.stop()
    restarted = start_rbac_server(launcher=launcher, store_uri=uri)
    assert restarted.password_token(user="joe", password="pw")
    grants = restarted.admin().run(sql='SHOW GRANTS FOR ROLE "data team"').to_pylist()
    assert [(row["granted_to"], row["privilege"], row["columns"]) for row in grants] == [("Data Team", "SELECT", "id")]


def test_connection_errors_never_echo_the_connection_string(launcher, pg_store):
    secret = "not-the-password-8c1f"
    parts = urllib.parse.urlsplit(pg_store.new_database())
    wrong_password = urllib.parse.urlunsplit(parts._replace(
        netloc=f"{parts.username}:{secret}@{parts.hostname}:{parts.port}"))
    running = launcher.start(env=rbac_env(store_uri=wrong_password), expect_up=False)
    try:
        assert running.process.wait(timeout=60) == 1
    except subprocess.TimeoutExpired:
        pytest.fail(reason="the server started with a wrong store password: does the test PostgreSQL "
                           "check passwords (not trust authentication)?")
    log = running.log()
    assert secret not in log, log
    assert "could not connect to the PostgreSQL store" in log, log
    # The reason survives, so an operator can still tell what went wrong.
    assert "password authentication failed" in log, log
    # The same with a libpq key=value connection string.
    key_value = (f"host={parts.hostname} port={parts.port} user={parts.username} "
                 f"dbname={parts.path.lstrip('/')} password={secret}")
    running = launcher.start(env=rbac_env(store_uri=key_value), expect_up=False)
    assert running.process.wait(timeout=60) == 1
    assert secret not in running.log(), running.log()
    assert "could not connect to the PostgreSQL store" in running.log()


def test_the_store_lives_in_its_own_schema_and_no_session_can_reach_it(launcher, pg_store):
    import psycopg
    uri = pg_store.new_database()
    server = start_rbac_server(launcher=launcher, store_uri=uri)
    expect_allowed(client=server.admin(), sql="CREATE USER probe")
    with psycopg.connect(conninfo=uri) as connection:
        tables = {row[0] for row in connection.execute(
            query="SELECT table_name FROM information_schema.tables WHERE table_schema = 'hardcharger_rbac'")}
    assert {"users", "roles", "memberships", "object_grants", "owners", "meta"} <= tables, tables
    # The store is attached on a private DuckDB instance: the server's sessions, even
    # the administrator's, have no catalog for it.
    admin = server.admin()
    catalogs = {row["database_name"] for row in admin.run(sql="SELECT database_name FROM duckdb_databases()").to_pylist()}
    assert "rbac_store" not in catalogs, catalogs


def test_fresh_host_installs_only_the_store_extension_when_needed(launcher, store, tmp_path):
    # The file store needs no runtime module. PostgreSQL explicitly installs its signed
    # scanner into a fresh server cache; it is no longer part of the native executable.
    # The linux-arm64-tsan SDK instruments the scanner and links it into DuckDB.
    home = tmp_path / "fresh-home"
    home.mkdir()
    uri = store.new_database()
    server = start_rbac_server(launcher=launcher, store_uri=uri, env=home_env(home=home))
    expect_allowed(client=server.admin(), sql="CREATE ROLE installed")
    modules = list(home.rglob("*.duckdb_extension"))
    built_in = TSAN_EXTENSIONS or "postgres_scanner" in BASELINE_BUILT_IN
    expected = [] if built_in or uri.startswith("duckdb:") else ["postgres_scanner.duckdb_extension"]
    assert sorted(p.name for p in modules) == expected


def test_a_polling_server_exits_cleanly(launcher, store):
    # The engine polls the store's version every second on a thread of its own. It must be
    # stopped and joined before main() returns: a poll running while the process exits
    # read DuckDB objects its static destructors had freed (ThreadSanitizer: exit 66).
    for wait in (0.2, 1.1, 2.5):
        server = start_rbac_server(launcher=launcher, store_uri=store.new_database())
        expect_allowed(client=server.admin(), sql="CREATE ROLE poller")
        time.sleep(wait)  # stop at different points of the poll cycle
        server.running.process.send_signal(STOP_SIGNAL)
        assert server.running.process.wait(timeout=60) == 0, server.log()[-2000:]
