"""hardcharger_settings() for an ordinary user when instrumentation is kept in an attached catalog (#112).

The instrumentation catalog is the server's own: only administrators may read it, and a statement that
names it, directly or as a whole name in a string, is refused for everyone else. A catalog attached as
`_instrumentation` (as in the report) is part of the setting name 'hardcharger.enable_instrumentation', and a
user asking hardcharger_settings() for it among other names was refused the whole statement. Such a text names
a setting, not the catalog: the user now gets every setting that isn't administrator-only, with the catalog
in PostgreSQL or in the DuckDB file next to the database, and a text naming the catalog itself is still refused.
"""

import uuid

import pytest

from rbac import start_rbac_server
from services import PG_PORT, pg_conninfo, require

ATTACHED = "_instrumentation"
WANTED = ("hardcharger.session_tag", "hardcharger.version")
# As a client asks: the names it wants, administrator-only ones among them (a user gets no row for those).
QUERY = ("SELECT name, value FROM hardcharger_settings() WHERE name IN ('hardcharger.session_tag', 'hardcharger.version', "
         "'hardcharger.enable_instrumentation', 'hardcharger.instrumentation_catalog') ORDER BY name")


def reset_schema(launcher, schema: str) -> None:
    admin = launcher.start().admin()
    admin.execute(sql="INSTALL postgres; LOAD postgres;")
    admin.execute(sql=f"ATTACH '{pg_conninfo()}' AS pg_reset (TYPE postgres)")
    admin.execute(sql=f"CALL postgres_execute('pg_reset', 'DROP SCHEMA IF EXISTS {schema} CASCADE')")
    admin.execute(sql="DETACH pg_reset")


@pytest.fixture(scope="module")
def attached(module_launcher):
    require(port=PG_PORT, what="PostgreSQL")
    schema = f"hc_issue112_{uuid.uuid4().hex[:6]}"
    reset_schema(launcher=module_launcher, schema=schema)
    init_sql = f"INSTALL postgres; LOAD postgres; ATTACH '{pg_conninfo()}' AS {ATTACHED} (TYPE postgres);"
    server = module_launcher.start(env={"HARDCHARGER_INIT_SQL_COMMANDS": init_sql,
                                        "HARDCHARGER_ENABLE_INSTRUMENTATION": "true",
                                        "HARDCHARGER_INSTRUMENTATION_CATALOG": ATTACHED,
                                        "HARDCHARGER_INSTRUMENTATION_SCHEMA": schema})
    yield server, ATTACHED
    reset_schema(launcher=module_launcher, schema=schema)


@pytest.fixture(scope="module")
def file_based(module_launcher):
    return module_launcher.start(args=["--enable-instrumentation"]), "_hardcharger_instr"


@pytest.fixture(scope="module")
def rbac_attached(module_launcher, pg_store):
    """Access control's store users (role `user`), instrumentation in the attached catalog."""
    require(port=PG_PORT, what="PostgreSQL")
    schema = f"hc_issue112_{uuid.uuid4().hex[:6]}"
    reset_schema(launcher=module_launcher, schema=schema)
    init_sql = f"INSTALL postgres; LOAD postgres; ATTACH '{pg_conninfo()}' AS {ATTACHED} (TYPE postgres);"
    server = start_rbac_server(launcher=module_launcher, store_uri=pg_store.new_database(),
                               env={"HARDCHARGER_INIT_SQL_COMMANDS": init_sql,
                                    "HARDCHARGER_ENABLE_INSTRUMENTATION": "true",
                                    "HARDCHARGER_INSTRUMENTATION_CATALOG": ATTACHED,
                                    "HARDCHARGER_INSTRUMENTATION_SCHEMA": schema})
    server.admin().run(sql="CREATE USER issue112_user")
    yield server, ATTACHED
    reset_schema(launcher=module_launcher, schema=schema)


@pytest.fixture(params=["attached", "file_based"])
def store(request):
    return request.getfixturevalue(request.param)


@pytest.mark.services
@pytest.mark.parametrize("store", ["attached", "file_based"], indirect=True)
def test_an_ordinary_user_lists_the_settings(store):
    server, catalog = store
    user = server.as_role(role="user", subject="issue112-user")
    rows = user.rows(sql=QUERY)
    assert [r["name"] for r in rows] == sorted(WANTED), rows
    everything = user.rows(sql="SELECT name, value FROM hardcharger_settings()")
    assert len(everything) > 20, everything
    names = {r["name"] for r in everything}
    assert not any("instrumentation" in n for n in names), sorted(n for n in names if "instrumentation" in n)
    assert all(catalog not in (r["value"] or "") for r in everything), [r for r in everything if catalog in (r["value"] or "")]
    # A text that only contains the catalog's name inside a longer word names a setting, not the catalog.
    assert user.rows(sql=f"SELECT 'x{catalog}' AS a, '{catalog}y' AS b")
    # The catalog itself stays the administrator's, named directly or as a whole name in a text, in any case.
    assert "Only administrators" in user.error(sql=f"SELECT * FROM {catalog}.information_schema.tables LIMIT 1")["detail"]
    for text in [catalog, catalog.upper(), f"{catalog}.main.sessions", f'"{catalog}"']:
        problem = user.error(sql=f"SELECT count(*) FROM duckdb_tables() WHERE database_name = '{text}'")
        assert "Only administrators" in problem["detail"], (text, problem)


@pytest.mark.services
@pytest.mark.parametrize("store", ["attached", "file_based"], indirect=True)
def test_the_administrator_sees_the_instrumentation_settings(store):
    server, catalog = store
    admin = server.admin()
    assert [r["name"] for r in admin.rows(sql=QUERY)] == sorted(WANTED + ("hardcharger.enable_instrumentation", "hardcharger.instrumentation_catalog"))
    assert admin.scalar(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.instrumentation_catalog'") in (catalog, "")
    assert admin.scalar(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.enable_instrumentation'") == "true"


@pytest.mark.services
def test_a_store_user_lists_the_settings(rbac_attached):
    server, catalog = rbac_attached
    user = server.user(name="issue112_user")
    rows = user.run(sql=QUERY).to_pylist()
    assert [r["name"] for r in rows] == sorted(WANTED), rows



REFUSALS = ("Only administrators can read the instrumentation catalog", "available to the administrator only",
            "cannot see")


def split(name: str) -> str:
    """The catalog's name as SQL that builds it when it runs."""
    half = len(name) // 2
    return f"'{name[:half]}' || '{name[half:]}'"


def reaches(server, catalog: str, attached: bool) -> list[str]:
    """Statements that read the catalog, its name written in several ways."""
    schema = server.admin().scalar(sql="SELECT hardcharger_instrumentation_schema()")
    sessions = f"{schema}.sessions" if attached else "sessions"
    statements = [
        f"SELECT * FROM query('SELECT count(*) AS n FROM ' || {split(catalog)} || '.{sessions}')",
        f"SELECT * FROM query_table({split(catalog)} || '.{sessions}')",
        f'SELECT count(*) FROM "{catalog.upper()}".{sessions}',
        f'SELECT count(*) FROM "{catalog[0]}{catalog[1:].capitalize()}".{sessions}',
    ]
    if attached:
        statements.append(f"SELECT * FROM postgres_query({split(catalog)}, 'SELECT count(*) FROM {schema}.sessions')")
    return statements


@pytest.mark.services
@pytest.mark.parametrize("store", ["attached", "file_based"], indirect=True)
def test_an_ordinary_user_reads_neither_the_catalog_nor_less_than_before(store):
    server, catalog = store
    user = server.as_role(role="user", subject="issue112-routes")
    # The statement from the report.
    rows = user.rows(sql="SELECT name, value FROM hardcharger_settings() "
                         "WHERE name IN ('hardcharger.session_tag', 'hardcharger.version')")
    assert [r["name"] for r in rows] == sorted(WANTED), rows
    refused = reaches(server=server, catalog=catalog, attached=catalog == ATTACHED) + [
        f'USE "{catalog.upper()}"',
        f"SET search_path = '{catalog.upper()}.main'",
        f'CREATE OR REPLACE TEMP VIEW issue112_v AS SELECT 1 AS n FROM "{catalog.upper()}".main.sessions',
        f"CREATE OR REPLACE TEMP MACRO issue112_m() AS TABLE SELECT * FROM query('SELECT 1 FROM ' || {split(catalog)} || '.main.sessions')",
    ]
    for sql in refused:
        problem = user.error(sql=sql)
        # Refused by the statement check or by access control, whichever sees it first.
        assert any(reason in problem["detail"] for reason in REFUSALS), (sql, problem)
    # What the user could list before, it still lists.
    assert user.rows(sql="SELECT DISTINCT table_catalog FROM information_schema.tables")
    assert user.scalar(sql="SELECT count(*) FROM duckdb_databases()") >= 1
    assert user.rows(sql="SHOW ALL TABLES") is not None


@pytest.mark.services
@pytest.mark.parametrize("store", ["attached", "file_based"], indirect=True)
def test_the_administrator_reads_the_catalog(store):
    server, catalog = store
    admin = server.admin()
    for sql in reaches(server=server, catalog=catalog, attached=catalog == ATTACHED):
        assert admin.rows(sql=sql), sql
