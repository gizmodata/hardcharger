"""Access records (owner, grants, row policies, masks) follow the object, not only its name.

DuckDB's catalog is versioned: while one transaction drops, replaces or renames an object, other
transactions still see the object as it was, and a transaction that began earlier keeps seeing
it after the change commits. A statement reads or writes an object only with the access records
of the object it sees: when a name's records now belong to another object (or the object it
sees is gone and its policies with it), the statement is refused and says to run again in a new
transaction. A change that gives nobody anything new and keeps every policy (its owner
replacing or swapping a table, a drop of a table with no policies) refuses nobody.
"""

import threading

import pyarrow as pa
import pytest

from rbac import ChargewireError, expect_allowed, expect_blocked, start_rbac_server

# The refusal of a statement that sees an object other than the one its name's records are for.
REPLACED = "its access-control records are not those of the object this transaction sees"
# The refusal of a read of a DuckLake table at an older version of the lake, when the name has
# been more than one object in the versions the lake keeps.
OTHER_VERSION = "is not the one the name's access-control records are for"
# A store servers may share keeps a name's records for their owner when someone else drops the
# object, and refuses another principal's object of that name.
KEPT_FOR_OWNER = "belongs to an object"


@pytest.fixture(scope="module")
def server(module_launcher, store, tmp_path_factory):
    directory = tmp_path_factory.mktemp("replacement")
    running = start_rbac_server(launcher=module_launcher, store_uri=store.new_database(),
                                args=["--database", str(directory / "v.duckdb")])
    running.admin().run(sql=f"ATTACH '{directory / 'second.duckdb'}' AS second")
    return running


@pytest.fixture(scope="module")
def lake(server, tmp_path_factory):
    """A DuckLake catalog `lake` on the server (it keeps every version of its tables)."""
    directory = tmp_path_factory.mktemp("lake")
    (directory / "data").mkdir()
    for sql in ["INSTALL ducklake", "LOAD ducklake",
                f"ATTACH 'ducklake:{directory}/meta.ducklake' AS lake (DATA_PATH '{directory}/data/')"]:
        expect_allowed(client=server.admin(), sql=sql)
    return "lake"


def people(server, name: str, catalog: str = ""):
    """Schema `name` (in `catalog`, else the server's own): bob and mal may create and drop
    tables and views in it, and hold no SELECT on each other's; rdr reads the whole schema."""
    admin = server.admin()
    schema = f"{catalog}.{name}" if catalog else name
    for sql in [f"CREATE SCHEMA {schema}", f"CREATE ROLE {name}_makers", f"CREATE ROLE {name}_readers",
                f"CREATE USER {name}_bob", f"CREATE USER {name}_mal", f"CREATE USER {name}_rdr",
                f"GRANT {name}_makers TO USER {name}_bob", f"GRANT {name}_makers TO USER {name}_mal",
                f"GRANT {name}_readers TO USER {name}_rdr",
                f"GRANT USAGE, CREATE TABLE, CREATE VIEW, DROP TABLE, DROP VIEW ON SCHEMA {schema} TO {name}_makers",
                f"GRANT USAGE, SELECT ON SCHEMA {schema} TO {name}_readers"]:
        expect_allowed(client=admin, sql=sql)
    return admin, schema


def user(server, name: str, who: str):
    return server.user(name=f"{name}_{who}")


def users(server, name: str, who: list[str]) -> list:
    """A session of each (one name twice: two sessions of that user)."""
    return [user(server=server, name=name, who=one) for one in who]


def rows(client, sql: str) -> list:
    return client.run(sql=sql).to_pylist()


def attempt(client, sql: str):
    """("rows", [...]) or ("refused", detail): whatever error ended it, it handed back no rows."""
    try:
        return ("rows", rows(client=client, sql=sql))
    except ChargewireError as error:
        return ("refused", error.detail)


def in_a_transaction(client, touching: str):
    """An open transaction that has read the catalog `touching` is in (so it keeps seeing that
    catalog as it is now)."""
    client.run(sql="BEGIN")
    client.run(sql=f"SELECT count(*) AS n FROM {touching}")
    return client


def grants(admin, name: str) -> list[tuple]:
    table = admin.run(sql="SELECT grantee, privilege, object_type, object_name FROM hardcharger_grants() "
                          f"WHERE schema_name = '{name}' ORDER BY ALL")
    return [tuple(row.values()) for row in table.to_pylist()]


def replace(client, schema: str, how: str) -> bool:
    """`client` puts a table of its own where {schema}.t is, in the transaction it is in. False
    when the store keeps the name for the owner of the table that is there (KEPT_FOR_OWNER)."""
    steps = {"drop_create": [f"DROP TABLE {schema}.t", f"CREATE TABLE {schema}.t AS SELECT 'new' AS x"],
             "create_or_replace": [f"CREATE OR REPLACE TABLE {schema}.t AS SELECT 'new' AS x"],
             "rename_onto": [f"DROP TABLE {schema}.t", f"ALTER TABLE {schema}.spare RENAME TO t"]}[how]
    for sql in steps:
        try:
            client.run(sql=sql)
        except ChargewireError as error:
            assert KEPT_FOR_OWNER in error.detail, f"{sql}: {error}"
            return False
    return True


HOW = ["drop_create", "create_or_replace", "rename_onto"]


@pytest.mark.parametrize("how", HOW)
def test_an_uncommitted_replacement_gives_other_sessions_nothing(server, how):
    name = f"open_{how}"
    admin, schema = people(server=server, name=name)
    bob, mal, other, reader = users(server=server, name=name, who=["bob", "mal", "mal", "rdr"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    mal.run(sql=f"CREATE TABLE {schema}.spare AS SELECT 'new' AS x")
    expect_blocked(client=other, sql=f"SELECT x FROM {schema}.t", why="no SELECT privilege")
    before = grants(admin=admin, name=name)

    mal.run(sql="BEGIN")
    replaced = replace(client=mal, schema=schema, how=how)
    # Every other session still sees bob's table: the same user's included.
    outcome = attempt(client=other, sql=f"SELECT x FROM {schema}.t")
    assert outcome[0] == "refused", outcome
    if replaced:
        assert REPLACED in outcome[1], outcome
        # The session that made the new table uses it.
        assert rows(client=mal, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
        mal.run(sql=f"INSERT INTO {schema}.t VALUES ('more')")
        # Whoever reads by a grant the change leaves alone goes on reading the old table; its
        # owner, whose right went with the owner record, waits for the end of the change.
        assert rows(client=reader, sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]
        assert rows(client=user(server=server, name=name, who="rdr"), sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]
        expect_blocked(client=bob, sql=f"SELECT x FROM {schema}.t", why="no SELECT privilege")
        # The administrator is not.
        assert rows(client=admin, sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]
    mal.run(sql="ROLLBACK")
    # Rolled back: bob's table, with the access it had.
    assert rows(client=bob, sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]
    assert grants(admin=admin, name=name) == before
    for client in (mal, other):
        expect_blocked(client=client, sql=f"SELECT x FROM {schema}.t", why="no SELECT privilege")


@pytest.mark.parametrize("how", HOW)
def test_a_committed_replacement_is_the_new_owners_for_new_transactions(server, how):
    name = f"done_{how}"
    admin, schema = people(server=server, name=name)
    bob, mal, other = users(server=server, name=name, who=["bob", "mal", "mal"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    mal.run(sql=f"CREATE TABLE {schema}.spare AS SELECT 'new' AS x")
    mal.run(sql="BEGIN")
    replaced = replace(client=mal, schema=schema, how=how)
    mal.run(sql="COMMIT" if replaced else "ROLLBACK")
    if not replaced:
        assert rows(client=bob, sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]
        return
    for client in (mal, other):
        assert rows(client=client, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
    expect_blocked(client=bob, sql=f"SELECT x FROM {schema}.t", why="no SELECT privilege")


@pytest.mark.parametrize("catalog", ["", "second"])
@pytest.mark.parametrize("recreated", [True, False])
@pytest.mark.parametrize("dropper", ["mal", "bob", "admin"])
def test_an_older_transaction_gets_nothing_from_a_later_objects_records(server, dropper, recreated, catalog):
    name = f"older_{dropper}_{'re' if recreated else 'gone'}_{catalog or 'v'}"
    admin, schema = people(server=server, name=name, catalog=catalog)
    bob, mal = users(server=server, name=name, who=["bob", "mal"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    statements = [f"SELECT x FROM {schema}.t", f"CREATE TABLE {schema}.copy AS SELECT * FROM {schema}.t",
                  f"INSERT INTO {schema}.t VALUES ('mine')", f"DELETE FROM {schema}.t",
                  f"UPDATE {schema}.t SET x = 'mine'", f"ALTER TABLE {schema}.t ADD COLUMN y INT",
                  f"DROP TABLE {schema}.t", "ingest", "list"]
    # One older transaction of mal's for each (a refused statement may end its transaction).
    older = {sql: in_a_transaction(client=user(server=server, name=name, who="mal"), touching="duckdb_schemas()")
             for sql in statements}
    {"mal": mal, "bob": bob, "admin": admin}[dropper].run(sql=f"DROP TABLE {schema}.t")
    created = False
    if recreated:
        created = attempt(client=mal, sql=f"CREATE TABLE {schema}.t AS SELECT 'new' AS x")
        assert created[0] == "rows" or KEPT_FOR_OWNER in created[1], created
        created = created[0] == "rows"
    # The older transactions still see bob's table. mal never held a privilege on it.
    for sql, client in older.items():
        if sql == "list":
            listed = client.metadata(kind="tables", catalog=catalog or "v", db_schema_filter_pattern=name)
            assert "t" not in listed.column("table_name").to_pylist()
            continue
        if sql == "ingest":
            try:
                client.ingest(table="t", rows=pa.table({"x": ["mine"]}), mode="append", catalog=catalog or "v",
                              schema=name)
                outcome = ("rows", "ingested")
            except ChargewireError as error:
                outcome = ("refused", error.detail)
        else:
            outcome = attempt(client=client, sql=sql)
        assert outcome[0] == "refused", (sql, outcome)
        if created:
            assert REPLACED in outcome[1], (sql, outcome)
    for client in older.values():
        client.run(sql="ROLLBACK")
    # A new transaction sees what is there now.
    if created:
        assert rows(client=older[statements[0]], sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
        expect_blocked(client=bob, sql=f"SELECT x FROM {schema}.t", why="no SELECT privilege")


@pytest.mark.parametrize("protection", ["row_policy", "mask"])
@pytest.mark.parametrize("dropper", ["bob", "admin"])
def test_an_older_transaction_does_not_outlive_the_policies_of_a_dropped_table(server, dropper, protection):
    name = f"policy_{dropper}_{protection}"
    admin, schema = people(server=server, name=name)
    bob, rdr = users(server=server, name=name, who=["bob", "rdr"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT * FROM (VALUES ('public', 'a'), ('secret', 'b')) v(x, y)")
    if protection == "row_policy":
        admin.run(sql=f"CREATE ROW POLICY {name}_p ON {schema}.t USING (x <> 'secret')")
        limited = [{"x": "public"}]
    else:
        admin.run(sql=f"CREATE MASKING POLICY {name}_m AS (val VARCHAR) RETURNS VARCHAR -> 'XXX'")
        admin.run(sql=f"ALTER TABLE {schema}.t MODIFY COLUMN x SET MASKING POLICY {name}_m")
        limited = [{"x": "XXX"}, {"x": "XXX"}]
    older = in_a_transaction(client=rdr, touching="duckdb_schemas()")
    assert rows(client=older, sql=f"SELECT x FROM {schema}.t ORDER BY y") == limited
    {"bob": bob, "admin": admin}[dropper].run(sql=f"DROP TABLE {schema}.t")
    # The older transaction reads the table limited as before, or not at all.
    outcome = attempt(client=older, sql=f"SELECT x FROM {schema}.t ORDER BY y")
    assert outcome == ("rows", limited) or (outcome[0] == "refused" and REPLACED in outcome[1]), outcome
    older.run(sql="ROLLBACK")


@pytest.mark.parametrize("granted", ["schema", "table"])
@pytest.mark.parametrize("how", ["rename_swap", "create_or_replace", "drop_create"])
def test_an_owners_own_swap_refuses_no_reader(server, how, granted):
    """The usual rebuild of a table by its owner: readers of the schema keep reading, the ones
    in an older transaction what they saw, the others the old table until the commit."""
    name = f"swap_{how}_{granted}"
    admin, schema = people(server=server, name=name)
    # The readers hold SELECT on the schema (rdr), or on the table alone (mal, by bob's grant).
    reader = "rdr" if granted == "schema" else "mal"
    bob, older, now = users(server=server, name=name, who=["bob", reader, reader])
    grant = [f"GRANT SELECT ON {schema}.t TO {name}_makers"] if granted == "table" else []
    for sql in [f"CREATE TABLE {schema}.t AS SELECT 'v1' AS x", *grant]:
        bob.run(sql=sql)
    in_a_transaction(client=older, touching="duckdb_schemas()")
    assert rows(client=older, sql=f"SELECT x FROM {schema}.t") == [{"x": "v1"}]
    if how == "rename_swap":
        for sql in [f"CREATE TABLE {schema}.t__tmp AS SELECT 'v2' AS x",
                    *[sql.replace(".t TO", ".t__tmp TO") for sql in grant]]:
            bob.run(sql=sql)
    steps = {"rename_swap": [f"ALTER TABLE {schema}.t RENAME TO t__backup",
                             f"ALTER TABLE {schema}.t__tmp RENAME TO t"],
             "create_or_replace": [f"CREATE OR REPLACE TABLE {schema}.t AS SELECT 'v2' AS x"],
             # (A table made anew has no grants: its owner grants again, here before the commit.)
             "drop_create": [f"DROP TABLE {schema}.t", f"CREATE TABLE {schema}.t AS SELECT 'v2' AS x", *grant]}[how]
    bob.run(sql="BEGIN")
    for sql in steps:
        bob.run(sql=sql)
        if granted == "table" and how == "drop_create" and sql != steps[-1]:
            continue  # between the new table and its grant, the name's records grant nothing
        assert rows(client=now, sql=f"SELECT x FROM {schema}.t") == [{"x": "v1"}], sql
        assert rows(client=older, sql=f"SELECT x FROM {schema}.t") == [{"x": "v1"}], sql
    assert rows(client=bob, sql=f"SELECT x FROM {schema}.t") == [{"x": "v2"}]
    bob.run(sql="COMMIT")
    if how == "rename_swap":
        bob.run(sql=f"DROP TABLE {schema}.t__backup")
    assert rows(client=now, sql=f"SELECT x FROM {schema}.t") == [{"x": "v2"}]
    assert rows(client=older, sql=f"SELECT x FROM {schema}.t") == [{"x": "v1"}]
    older.run(sql="COMMIT")
    assert rows(client=older, sql=f"SELECT x FROM {schema}.t") == [{"x": "v2"}]
    assert rows(client=bob, sql=f"SELECT x FROM {schema}.t") == [{"x": "v2"}]


@pytest.mark.parametrize("ending", ["COMMIT", "ROLLBACK"])
@pytest.mark.parametrize("how", HOW)
def test_a_grant_on_a_replacement_lasts_only_if_it_commits(server, how, ending):
    name = f"grant_{how}_{ending.lower()}"
    admin, schema = people(server=server, name=name)
    bob, mal, other = users(server=server, name=name, who=["bob", "mal", "mal"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    mal.run(sql=f"CREATE TABLE {schema}.spare AS SELECT 'new' AS x")
    before = grants(admin=admin, name=name)
    mal.run(sql="BEGIN")
    if not replace(client=mal, schema=schema, how=how):
        mal.run(sql="ROLLBACK")
        return
    # A grant on the name is now a grant on the new table: its owner's to make, in the session
    # that made the table or another, and nothing on the table everyone else still sees.
    mal.run(sql=f"GRANT SELECT ON {schema}.t TO {name}_makers")
    other.run(sql=f"GRANT INSERT ON {schema}.t TO {name}_makers")
    for client in (other, bob):
        for sql in [f"SELECT x FROM {schema}.t", f"INSERT INTO {schema}.t VALUES ('theirs')"]:
            expect_blocked(client=client, sql=sql, why=REPLACED)
    mal.run(sql=ending)
    if ending == "COMMIT":
        assert rows(client=bob, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
        return
    assert grants(admin=admin, name=name) == before
    for client in (mal, other):
        expect_blocked(client=client, sql=f"SELECT x FROM {schema}.t", why="no SELECT privilege")
    assert rows(client=bob, sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]


@pytest.mark.parametrize("dropper", ["bob", "admin"])
def test_an_older_transaction_gets_nothing_from_a_schema_made_again(server, dropper):
    name = f"schema_{dropper}"
    admin, schema = people(server=server, name=name)
    admin.run(sql=f"GRANT CREATE SCHEMA ON CATALOG v TO {name}_makers")
    bob, mal = users(server=server, name=name, who=["bob", "mal"])
    bob.run(sql=f"CREATE SCHEMA {name}_s")
    bob.run(sql=f"CREATE TABLE {name}_s.t AS SELECT 'old' AS x")
    older = in_a_transaction(client=user(server=server, name=name, who="mal"), touching="duckdb_schemas()")
    {"bob": bob, "admin": admin}[dropper].run(sql=f"DROP SCHEMA {name}_s CASCADE")
    mal.run(sql=f"CREATE SCHEMA {name}_s")
    mal.run(sql=f"CREATE TABLE {name}_s.t AS SELECT 'new' AS x")
    for sql in [f"SELECT x FROM {name}_s.t", f"CREATE TABLE {name}_s.mine AS SELECT 1 AS n",
                f"DROP TABLE {name}_s.t"]:
        outcome = attempt(client=older, sql=sql)
        assert outcome[0] == "refused" and REPLACED in outcome[1], (sql, outcome)
    older.run(sql="ROLLBACK")
    assert rows(client=older, sql=f"SELECT x FROM {name}_s.t") == [{"x": "new"}]


def test_an_older_transaction_reads_a_replaced_view_with_no_ones_rights_but_its_own(server):
    name = "view"
    admin, schema = people(server=server, name=name)
    bob, mal = users(server=server, name=name, who=["bob", "mal"])
    bob.run(sql=f"CREATE TABLE {schema}.base AS SELECT 'old' AS x")
    bob.run(sql=f"CREATE VIEW {schema}.v AS SELECT x FROM {schema}.base")
    older = in_a_transaction(client=user(server=server, name=name, who="mal"), touching="duckdb_schemas()")
    admin.run(sql=f"DROP VIEW {schema}.v")
    mal.run(sql=f"CREATE VIEW {schema}.v AS SELECT 'new' AS x")
    outcome = attempt(client=older, sql=f"SELECT x FROM {schema}.v")
    assert outcome[0] == "refused" and REPLACED in outcome[1], outcome
    older.run(sql="ROLLBACK")
    assert rows(client=older, sql=f"SELECT x FROM {schema}.v") == [{"x": "new"}]


def test_a_prepared_statement_is_checked_against_what_its_run_sees(server):
    name = "prepared"
    admin, schema = people(server=server, name=name)
    bob, mal, rdr = users(server=server, name=name, who=["bob", "mal", "rdr"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    admin.run(sql=f"CREATE ROW POLICY {name}_p ON {schema}.t USING (x <> 'old')")
    prepared = rdr.prepare(sql=f"SELECT x FROM {schema}.t")
    assert rdr.execute_prepared(prepared_id=prepared).to_pylist() == []
    older = in_a_transaction(client=rdr, touching="duckdb_schemas()")
    admin.run(sql=f"DROP TABLE {schema}.t")
    with pytest.raises(ChargewireError) as refused:
        older.execute_prepared(prepared_id=prepared)
    assert REPLACED in refused.value.detail
    older.run(sql="ROLLBACK")


def test_a_transaction_that_has_read_nothing_yet_sees_what_is_committed_when_it_first_reads(server):
    name = "unread"
    admin, schema = people(server=server, name=name)
    bob, mal, rdr = users(server=server, name=name, who=["bob", "mal", "rdr"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    for client in (mal, rdr):
        client.run(sql="BEGIN")
    admin.run(sql=f"DROP TABLE {schema}.t")
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'new' AS x")
    bob.run(sql=f"GRANT SELECT ON {schema}.t TO {name}_makers")
    # Their transactions read the catalog only now: they see the new table, and its records
    # are theirs to use.
    for client in (mal, rdr):
        assert rows(client=client, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
        client.run(sql="COMMIT")


def test_the_session_that_replaces_a_table_lists_and_describes_its_own(server):
    name = "own"
    admin, schema = people(server=server, name=name)
    bob, mal, other = users(server=server, name=name, who=["bob", "mal", "mal"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    mal.run(sql="BEGIN")
    mal.run(sql=f"CREATE TABLE {schema}.fresh AS SELECT 1 AS n")
    if not replace(client=mal, schema=schema, how="drop_create"):
        mal.run(sql="ROLLBACK")
        return

    def tables(client):
        listed = client.metadata(kind="tables", catalog="v", db_schema_filter_pattern=name)
        return sorted(listed.column("table_name").to_pylist())

    def columns(client):
        return rows(client=client, sql="SELECT column_name FROM information_schema.columns "
                                       f"WHERE table_schema = '{name}' AND table_name = 't' ORDER BY 1")

    assert tables(client=mal) == ["fresh", "t"]
    assert columns(client=mal) == [{"column_name": "x"}]
    # Nobody else is shown the table that is still bob's as if it were the new owner's.
    assert tables(client=other) == []
    assert columns(client=other) == []
    assert tables(client=bob) == []
    mal.run(sql="COMMIT")
    assert tables(client=other) == ["fresh", "t"]
    assert columns(client=other) == [{"column_name": "x"}]
    assert tables(client=bob) == []


@pytest.mark.parametrize("dropper", ["bob", "admin"])
def test_an_older_transaction_on_a_lake_gets_nothing_from_a_later_tables_records(server, lake, dropper):
    name = f"lake_older_{dropper}"
    admin, schema = people(server=server, name=name, catalog=lake)
    bob, mal, older = (user(server=server, name=name, who="bob"), user(server=server, name=name, who="mal"),
                       user(server=server, name=name, who="mal"))
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    mal.run(sql=f"CREATE TABLE {schema}.mine AS SELECT 1 AS n")
    in_a_transaction(client=older, touching=f"{schema}.mine")
    {"bob": bob, "admin": admin}[dropper].run(sql=f"DROP TABLE {schema}.t")
    mal.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'new' AS x")
    outcome = attempt(client=older, sql=f"SELECT x FROM {schema}.t")
    assert outcome[0] == "refused" and REPLACED in outcome[1], outcome
    older.run(sql="ROLLBACK")
    assert rows(client=older, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]


@pytest.mark.parametrize("how", ["drop_create", "owner_drops", "renamed_away", "schema_again"])
def test_a_lake_table_is_read_at_an_older_version_only_under_a_name_that_was_always_its_own(server, lake, how):
    name = f"lake_{how}"
    admin, schema = people(server=server, name=name, catalog=lake)
    bob, mal, reader = (user(server=server, name=name, who="bob"), user(server=server, name=name, who="mal"),
                        user(server=server, name=name, who="rdr"))
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    bob.run(sql=f"CREATE TABLE {schema}.kept AS SELECT 'one' AS x")
    version = rows(client=admin, sql=f"SELECT max(snapshot_id) AS v FROM ducklake_snapshots('{lake}')")[0]["v"]
    bob.run(sql=f"INSERT INTO {schema}.kept VALUES ('two')")
    older, kept = (f"SELECT x FROM {schema}.t AT (VERSION => {version})",
                   f"SELECT x FROM {schema}.kept AT (VERSION => {version})")
    assert rows(client=reader, sql=kept) == [{"x": "one"}]
    expect_blocked(client=mal, sql=older, why="no SELECT privilege")

    # The name t goes to a table of mal's.
    if how == "drop_create":
        mal.run(sql=f"DROP TABLE {schema}.t")
    elif how == "owner_drops":
        bob.run(sql=f"DROP TABLE {schema}.t")
    elif how == "renamed_away":
        bob.run(sql=f"ALTER TABLE {schema}.t RENAME TO t_before")
    else:
        for sql in [f"DROP SCHEMA {schema} CASCADE", f"CREATE SCHEMA {schema}",
                    f"GRANT USAGE, CREATE TABLE, DROP TABLE ON SCHEMA {schema} TO {name}_makers",
                    f"GRANT USAGE, SELECT ON SCHEMA {schema} TO {name}_readers"]:
            admin.run(sql=sql)
    created = attempt(client=mal, sql=f"CREATE TABLE {schema}.t AS SELECT 'new' AS x")
    assert created[0] == "rows" or KEPT_FOR_OWNER in created[1], created

    # What the name was before is not mal's (nor anyone's the new table is granted to).
    for sql in [older, f"DESCRIBE {older}", f"CREATE TABLE {schema}.copy AS {older}"]:
        outcome = attempt(client=mal, sql=sql)
        assert outcome[0] == "refused", (sql, outcome)
        if created[0] == "rows":
            assert OTHER_VERSION in outcome[1], (sql, outcome)
    if created[0] == "rows":
        assert rows(client=mal, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
        assert attempt(client=reader, sql=older)[0] == "refused"
    # The administrator reads every version, and a name that has been one table is read at any
    # of them by whoever may read it.
    assert rows(client=admin, sql=older) == [{"x": "old"}]
    if how != "schema_again":
        assert rows(client=reader, sql=kept) == [{"x": "one"}]
        assert [row["column_name"] for row in rows(client=reader, sql=f"DESCRIBE {kept}")] == ["x"]
        assert rows(client=reader, sql=f"SELECT count(*) AS n FROM {schema}.kept") == [{"n": 2}]


def test_readers_racing_replacements_never_read_the_replaced_tables_rows(server):
    name = "racing"
    admin, schema = people(server=server, name=name)
    bob, mal = users(server=server, name=name, who=["bob", "mal"])
    done, seen, failures = threading.Event(), {"old": 0, "new": 0, "refused": 0}, []

    def read(client, in_transaction: bool):
        # mal's, in its own session: bob's rows are never its to read, whatever the name's records say.
        try:
            while not done.is_set():
                if in_transaction:
                    attempt(client=client, sql="BEGIN")
                for _ in range(3):
                    outcome = attempt(client=client, sql=f"SELECT x FROM {schema}.t")
                    if outcome[0] == "rows" and outcome[1] not in ([], [{"x": "new"}]):
                        seen["old"] += 1
                        failures.append(outcome)
                    else:
                        seen["new" if outcome[0] == "rows" else "refused"] += 1
                if in_transaction:
                    # (A change of the user's records cancels what its sessions are running:
                    # a ROLLBACK too, which the next round's then makes up for.)
                    attempt(client=client, sql="ROLLBACK")
        except Exception as error:  # noqa: BLE001 - reported by the test's thread
            failures.append(repr(error))

    readers = [threading.Thread(target=read, kwargs={"client": user(server=server, name=name, who="mal"),
                                                     "in_transaction": in_transaction})
               for in_transaction in (False, True, False, True)]
    for reader in readers:
        reader.start()
    try:
        for round_ in range(25):
            bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
            mal.run(sql="BEGIN")
            replaced = replace(client=mal, schema=schema, how="drop_create" if round_ % 2 else "create_or_replace")
            mal.run(sql="COMMIT" if replaced and round_ % 3 else "ROLLBACK")
            admin.run(sql=f"DROP TABLE IF EXISTS {schema}.t")
    finally:
        done.set()
        for reader in readers:
            reader.join(timeout=60)
    assert not failures, failures[:3]
    assert seen["old"] == 0 and seen["refused"] > 0, seen


@pytest.mark.parametrize("how", ["dropped", "renamed", "schema_dropped"])
def test_a_lake_name_no_longer_in_use_is_read_at_an_older_version_by_an_administrator_only(server, lake, how):
    """A name that is not a table now has no records for its older versions to be read by."""
    name = f"lake_gone_{how}"
    admin, schema = people(server=server, name=name, catalog=lake)
    bob, reader = user(server=server, name=name, who="bob"), user(server=server, name=name, who="rdr")
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT * FROM (VALUES ('public', 'a'), ('secret', 'b')) v(x, y)")
    for sql in [f"CREATE ROW POLICY {name}_rows ON {schema}.t USING (x <> 'secret')",
                f"CREATE MASKING POLICY {name}_mask AS (val VARCHAR) RETURNS VARCHAR -> 'XXX'",
                f"ALTER TABLE {schema}.t MODIFY COLUMN y SET MASKING POLICY {name}_mask"]:
        admin.run(sql=sql)
    version = rows(client=admin, sql=f"SELECT max(snapshot_id) AS v FROM ducklake_snapshots('{lake}')")[0]["v"]
    bob.run(sql=f"CREATE TABLE {schema}.unrelated AS SELECT 1 AS n")
    older = f"SELECT x, y FROM {schema}.t AT (VERSION => {version}) ORDER BY x"
    assert rows(client=reader, sql=older) == [{"x": "public", "y": "XXX"}]
    {"dropped": lambda: bob.run(sql=f"DROP TABLE {schema}.t"),
     "renamed": lambda: bob.run(sql=f"ALTER TABLE {schema}.t RENAME TO t2"),
     "schema_dropped": lambda: admin.run(sql=f"DROP SCHEMA {schema} CASCADE")}[how]()
    for client in [reader, bob]:
        for sql in [older, f"DESCRIBE {older}", f"CREATE TEMP TABLE copied AS {older}"]:
            assert attempt(client=client, sql=sql)[0] == "refused", sql
    if how == "renamed":
        assert rows(client=reader, sql=f"SELECT x, y FROM {schema}.t2 ORDER BY x") == [
            {"x": "public", "y": "XXX"}]
    assert rows(client=admin, sql=older) == [{"x": "public", "y": "a"}, {"x": "secret", "y": "b"}]


@pytest.mark.parametrize("dropped_in", ["own transaction", "earlier"])
def test_a_lake_table_not_committed_yet_gives_nothing_on_the_names_older_versions(server, lake, dropped_in):
    name = "lake_open_" + dropped_in.replace(" ", "_")
    admin, schema = people(server=server, name=name, catalog=lake)
    bob, mal = user(server=server, name=name, who="bob"), user(server=server, name=name, who="mal")
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    version = rows(client=admin, sql=f"SELECT max(snapshot_id) AS v FROM ducklake_snapshots('{lake}')")[0]["v"]
    older = f"SELECT x FROM {schema}.t AT (VERSION => {version})"
    if dropped_in == "earlier":
        bob.run(sql=f"DROP TABLE {schema}.t")
    # One transaction for each: a refused statement ends its use.
    for sql in [older, f"DESCRIBE {older}", f"CREATE TEMP TABLE copied AS {older}"]:
        mal.run(sql="BEGIN")
        if dropped_in == "own transaction":
            mal.run(sql=f"DROP TABLE {schema}.t")
        created = attempt(client=mal, sql=f"CREATE TABLE {schema}.t AS SELECT 'new' AS x")
        assert created[0] == "rows" or KEPT_FOR_OWNER in created[1], created
        if created[0] == "rows":
            assert rows(client=mal, sql=f"SELECT x FROM {schema}.t") == [{"x": "new"}]
        assert attempt(client=mal, sql=sql)[0] == "refused", sql
        mal.run(sql="ROLLBACK")


@pytest.mark.parametrize("policy", [False, True], ids=["no policy", "row policy"])
@pytest.mark.parametrize("how", HOW)
def test_readers_go_on_while_an_administrator_replaces_a_table(server, how, policy):
    """A rebuild by the administrator (minutes, for a big one) refuses nobody who reads by a
    grant on the schema; a row policy that goes with the old table does."""
    name = f"rebuild_{how}_{'policy' if policy else 'plain'}"
    admin, schema = people(server=server, name=name)
    bob, older, reader = users(server=server, name=name, who=["bob", "rdr", "rdr"])
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT * FROM (VALUES ('old'), ('secret')) v(x)")
    admin.run(sql=f"CREATE TABLE {schema}.spare AS SELECT 'new' AS x")
    visible = [{"x": "old"}] if policy else [{"x": "old"}, {"x": "secret"}]
    if policy:
        admin.run(sql=f"CREATE ROW POLICY {name}_rows ON {schema}.t USING (x <> 'secret')")
    read = f"SELECT x FROM {schema}.t ORDER BY x"
    in_a_transaction(client=older, touching=f"{schema}.t")
    admin.run(sql="BEGIN")
    if not replace(client=admin, schema=schema, how=how):
        assert how == "rename_onto"  # a store servers may share: once the drop has committed
        admin.run(sql="ROLLBACK")
        assert rows(client=reader, sql=read) == visible
        return
    outcomes = [attempt(client=older, sql=read), attempt(client=reader, sql=read)]
    admin.run(sql="COMMIT")
    outcomes.append(attempt(client=older, sql=read) if outcomes[0][0] == "rows" else outcomes[0])
    for outcome in outcomes:
        if policy:
            # Filtered as before, or refused: never the row the policy hides.
            assert outcome == ("rows", visible) or REPLACED in outcome[1], outcome
        else:
            assert outcome == ("rows", visible), outcome
    older.run(sql="ROLLBACK")
    assert {"x": "new"} in rows(client=reader, sql=read)


def test_a_grant_to_others_after_a_swap_refuses_no_older_reader(server):
    name = "grant_after_swap"
    admin, schema = people(server=server, name=name)
    bob, older = users(server=server, name=name, who=["bob", "rdr"])
    mal = user(server=server, name=name, who="mal")
    bob.run(sql=f"CREATE TABLE {schema}.t AS SELECT 'old' AS x")
    in_a_transaction(client=older, touching=f"{schema}.t")
    mal.run(sql="BEGIN")
    mal.run(sql=f"CREATE TABLE {schema}.mine AS SELECT 1 AS n")
    bob.run(sql=f"CREATE OR REPLACE TABLE {schema}.t AS SELECT 'new' AS x")
    bob.run(sql=f"GRANT SELECT ON {schema}.t TO {name}_makers")
    assert rows(client=older, sql=f"SELECT x FROM {schema}.t") == [{"x": "old"}]
    # The grant is on the new table: not the older transaction of someone it is for.
    outcome = attempt(client=mal, sql=f"SELECT x FROM {schema}.t")
    assert outcome[0] == "refused" and REPLACED in outcome[1], outcome
