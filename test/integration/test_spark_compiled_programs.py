#!/usr/bin/env python3
"""Execute compiled Spark refresh programs and check them against the view query.

Native PRAGMA refresh never runs the Spark-only join rewrites (declared UNCHANGED sources shared across delta terms,
inclusion-exclusion over declared-unchanged leaves), so these scenarios run the compiled Spark delta statement
itself. Each scenario compiles the DuckDB and the Spark program with the same facts, replaces the DuckDB program's
delta statement(s) with the Spark one(s) translated to DuckDB syntax, runs that program after a batch of conflicting
DML, and checks bidirectional EXCEPT ALL between the MV and its query.
"""

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

GENERAL, UNCHANGED = "GENERAL", "UNCHANGED"


def run_duckdb(binary: Path, database: Path, sql: str, json_mode: bool = False) -> str:
    args = [str(binary), str(database), "-bail"] + (["-json"] if json_mode else ["-csv", "-noheader"])
    result = subprocess.run(args, input=sql, text=True, capture_output=True, check=False)
    if result.returncode != 0 or "Error" in result.stderr:
        raise RuntimeError(f"DuckDB failed:\n{result.stdout}\n{result.stderr}")
    return result.stdout.strip()


def _lateral_view(sql: str) -> str:
    """Spark `LATERAL VIEW explode(expr) t AS c` -> DuckDB `CROSS JOIN LATERAL (SELECT unnest(expr) AS c) t`."""
    out, i, key = [], 0, "LATERAL VIEW explode("
    while True:
        j = sql.find(key, i)
        if j < 0:
            out.append(sql[i:])
            return "".join(out)
        out.append(sql[i:j])
        k, depth = j + len(key), 1
        while depth:
            depth += {"(": 1, ")": -1}.get(sql[k], 0)
            k += 1
        alias = re.match(r'\s+("?\w+"?)\s+AS\s+("?\w+"?)', sql[k:])
        out.append(
            f"CROSS JOIN LATERAL (SELECT unnest({sql[j + len(key):k - 1]}) AS {alias.group(2)}) {alias.group(1)}"
        )
        i = k + alias.end()


def spark_to_duckdb(sql: str) -> str:
    sql = _lateral_view(sql.replace("`", '"'))
    sql = sql.replace("sequence(", "generate_series(").replace("array()", "[]::BIGINT[]")
    sql = re.sub(r"\.\* EXCEPT \(", ".* EXCLUDE (", sql)
    sql = sql.replace("<=>", " IS NOT DISTINCT FROM ")
    return re.sub(r"current_timestamp\(\)", "current_timestamp", sql)


def is_delta_statement(sql: str) -> bool:
    return sql.lstrip().startswith("WITH") and re.search(r"\bt0_", sql) is not None and "INSERT INTO" in sql


def compile_program(binary: Path, database: Path, view: str, dialect: str, shapes: dict) -> list:
    facts = {"target_dialect": dialect, "compile_only": True}
    if shapes:
        facts["delta_shape"] = shapes
    facts_json = json.dumps(facts).replace("'", "''")
    output = run_duckdb(
        binary,
        database,
        f"SELECT stmt_order, sql FROM openivm_compile_with_facts('{view}', '{facts_json}') ORDER BY stmt_order;",
        json_mode=True,
    )
    return [row["sql"] for row in json.loads(output)] if output else []


def changes(table: str) -> str:
    """Conflicting INSERT/UPDATE/DELETE on the same rows, consolidated by one refresh."""
    return f"""
INSERT INTO {table} SELECT i, i % 5, i % 9 FROM range(100, 110) r(i);
INSERT INTO {table} SELECT * FROM {table} WHERE id < 3;
UPDATE {table} SET v = v + 1 WHERE id % 4 = 0;
UPDATE {table} SET k = (k + 1) % 5 WHERE id % 7 = 2;
DELETE FROM {table} WHERE id % 6 = 1;
UPDATE {table} SET v = v * 2 WHERE id % 4 = 0;
DELETE FROM {table} WHERE id = 104;
INSERT INTO {table} VALUES (200, NULL, 1), (201, 2, NULL);
"""


def tables_sql(sizes: dict, plain: bool) -> str:
    """Tables with NULL keys and duplicate rows, or `plain` ones whose statistics fix a specific join order."""
    if plain:
        return "\n".join(
            f"CREATE TABLE {t}(id INT, k INT, v INT);\n"
            f"INSERT INTO {t} SELECT i, i % 5, (i * 7) % 11 FROM range({n}) r(i);"
            for t, n in sizes.items()
        )
    return "\n".join(
        f"CREATE TABLE {t}(id INT, k INT, v INT);\n"
        f"INSERT INTO {t} SELECT i, CASE WHEN i % 13 = 0 THEN NULL ELSE i % 5 END, (i * 7) % 11 FROM range({n}) r(i);\n"
        f"INSERT INTO {t} SELECT * FROM {t} WHERE id < 4;"
        for t, n in sizes.items()
    )


# `expect` maps a regex to its exact match count in the Spark delta statement, or to an inclusive (low, high) range.
def run_scenario(
    binary: Path,
    root: Path,
    name: str,
    sizes: dict,
    query: str,
    shapes: dict,
    expect: dict = None,
    changed_before_compile=None,
    changed_after_compile=None,
    plain_tables=False,
    extra_setup="",
    after_compile_sql=None,
):
    """Compile with the deltas of `changed_before_compile` pending, then add those of `changed_after_compile`.

    By default the program is compiled before any change, as a Spark program is, and the sources the facts do not
    declare UNCHANGED change afterwards. `after_compile_sql`, when given, replaces those changes."""
    database = root / name / "x.db"
    database.parent.mkdir()
    before = changed_before_compile or []
    if changed_after_compile is None:
        changed_after_compile = [t for t, s in shapes.items() if s != UNCHANGED]
    run_duckdb(
        binary,
        database,
        f"{tables_sql(sizes, plain_tables)}\n{extra_setup}\nCREATE MATERIALIZED VIEW mv AS {query};\n"
        + "".join(changes(t) for t in before),
    )
    native = compile_program(binary, database, "mv", "duckdb", shapes)
    spark = compile_program(binary, database, "mv", "spark", shapes)
    spark_deltas = [sql for sql in spark if is_delta_statement(sql)]
    native_delta_positions = [i for i, sql in enumerate(native) if is_delta_statement(sql)]
    if not spark_deltas or len(spark_deltas) != len(native_delta_positions):
        raise AssertionError(
            f"{name}: expected matching delta statements, got native "
            f"{len(native_delta_positions)} and spark {len(spark_deltas)}"
        )
    for needle, count in (expect or {}).items():
        found = sum(len(re.findall(needle, sql)) for sql in spark_deltas)
        low, high = count if isinstance(count, tuple) else (count, count)
        if not low <= found <= high:
            raise AssertionError(f"{name}: expected {count} matches of {needle!r} in the Spark delta, got {found}")
    if after_compile_sql is not None:
        run_duckdb(binary, database, after_compile_sql)
    elif changed_after_compile:
        run_duckdb(binary, database, "".join(changes(t) for t in changed_after_compile))
    program = list(native)
    for position, sql in zip(native_delta_positions, spark_deltas):
        program[position] = spark_to_duckdb(sql)
    run_duckdb(binary, database, "\n".join(program))
    mismatches = run_duckdb(
        binary,
        database,
        f"SELECT (SELECT count(*) FROM (SELECT * FROM mv EXCEPT ALL ({query}))), "
        f"(SELECT count(*) FROM (({query}) EXCEPT ALL SELECT * FROM mv));",
    )
    if mismatches != "0,0":
        raise AssertionError(f"{name}: compiled Spark refresh differs from the query (mv-q,q-mv = {mismatches})")
    print(f"{name}: ok")


def base_scans(table: str) -> str:
    return rf"(?i)from\s+`[^`]+`\.`main`\.`{table}`"


def run_distinct_repair(binary: Path, database: Path) -> None:
    query = """
        SELECT SUM(y) AS s FROM (
            SELECT CASE WHEN x = 0 THEN signbit(x)::DOUBLE ELSE x END AS y
            FROM (SELECT DISTINCT x FROM {source}) d
        ) p
    """
    setup = """
        SET threads = 1;
        SET openivm_disable_daemon = true;
        SET openivm_distinct_aux_state = true;
        CREATE TABLE t(id INT, x DOUBLE);
        INSERT INTO t VALUES (1,'-0.0'), (2,'0.0'), (3,'Infinity'), (4,5);
    """
    # Give the reference DISTINCT the sign whose support the existing state retains.
    expected = query.format(source="(SELECT * FROM t ORDER BY id DESC)")
    run_duckdb(binary, database, setup + f"CREATE MATERIALIZED VIEW mv AS {query.format(source='t')};")
    view_type = run_duckdb(binary, database, "SELECT type FROM openivm_views WHERE view_sql_name = 'mv';")
    if view_type != "8":
        raise AssertionError(f"distinct_repair: expected type 8, got {view_type}")
    batches = [
        """
        DELETE FROM t WHERE id IN (1,3);
        INSERT INTO t VALUES (5,'-0.0'), (6,12);
        UPDATE t SET x = 9 WHERE id = 6;
        DELETE FROM t WHERE id = 6;
        """,
        """
        DELETE FROM t WHERE x = 0;
        INSERT INTO t VALUES (7,15);
        UPDATE t SET x = 16 WHERE id = 7;
        DELETE FROM t WHERE id = 7;
        """,
    ]
    for batch in batches:
        program = compile_program(binary, database, "mv", "spark", {})
        replay = spark_to_duckdb(";\n".join(program) + ";\n")
        check = f"""
            SELECT (SELECT count(*) FROM (FROM mv EXCEPT ALL {expected})),
                   (SELECT count(*) FROM ({expected} EXCEPT ALL FROM mv));
        """
        mismatches = run_duckdb(binary, database, "SET threads = 1;\n" + batch + replay + check)
        diff = mismatches.splitlines()[-1]
        if diff != "0,0":
            raise AssertionError(f"distinct_repair: expected equal bags after replay, got {diff}")
        repair = [stmt for stmt in program if "openivm_repaired" in stmt]
        if len(repair) != 1 or "openivm_distinct_count_" not in repair[0]:
            raise AssertionError("distinct_repair: expected the repair to use the maintained DISTINCT state")
        if "EXISTS (SELECT 1 FROM openivm_repair_scope)" not in repair[0]:
            raise AssertionError("distinct_repair: expected the runtime scope to guard the repair scans")
    print("distinct_repair: ok")


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_spark_compiled_programs.py /path/to/duckdb")
    binary = Path(sys.argv[1])
    if not binary.exists() and binary.with_name(f"{binary.name}.exe").exists():
        binary = binary.with_name(f"{binary.name}.exe")
    binary = binary.resolve()
    if not binary.exists():
        raise SystemExit(f"DuckDB binary not found: {binary}")
    small = {t: 40 for t in "abcu"}
    with tempfile.TemporaryDirectory(prefix="openivm_spark_compiled_") as temp_dir:
        root = Path(temp_dir)
        # The unchanged dimension is joined once above the shared delta of (a JOIN b).
        run_scenario(
            binary,
            root,
            "shared_projection",
            small,
            "SELECT a.id, b.v AS bv, u.v AS uv FROM a JOIN b ON a.k = b.id JOIN u ON a.v = u.id",
            {"a": GENERAL, "b": GENERAL, "u": UNCHANGED},
            {base_scans("u"): 1},
        )
        # Joined first: inner joins are reassociated to lift it above the changing join.
        run_scenario(
            binary,
            root,
            "unchanged_first",
            small,
            "SELECT a.id, b.v AS bv, u.v AS uv FROM u JOIN a ON a.v = u.id JOIN b ON a.k = b.id",
            {"a": GENERAL, "b": GENERAL, "u": UNCHANGED},
            {base_scans("u"): 1},
        )
        # Inclusion-exclusion drops the delta terms of the declared-unchanged dimension.
        run_scenario(
            binary,
            root,
            "shared_aggregate",
            small,
            "SELECT u.v AS uv, SUM(a.v) AS s, COUNT(*) AS n FROM a JOIN b ON a.k = b.id "
            "JOIN u ON a.v = u.id GROUP BY u.v",
            {"a": GENERAL, "b": GENERAL, "u": UNCHANGED},
            {base_scans("u"): 1, "openivm_delta_u`": 0},
        )
        run_scenario(
            binary,
            root,
            "full_outer_below_unchanged",
            small,
            "SELECT a.id AS aid, b.id AS bid, u.v AS uv FROM a FULL OUTER JOIN b ON a.k = b.id "
            "JOIN u ON coalesce(a.v, b.v) = u.id",
            {"a": GENERAL, "b": GENERAL, "u": UNCHANGED},
            {"openivm_delta_u`": 0},
        )
        # The optimizer orders these y JOIN (u JOIN (a JOIN b)): the shared (a JOIN b) leaf sits beside a changing
        # leaf y, whose delta terms must all survive (#252: no pruning by compile-time deltas).
        chain_sizes = {"a": 12, "b": 12, "u": 2000, "y": 2000}
        chain = "FROM a JOIN b ON a.k = b.id JOIN u ON a.v = u.id JOIN y ON u.k = y.id"
        chain_shapes = {"a": GENERAL, "b": GENERAL, "u": UNCHANGED, "y": GENERAL}
        run_scenario(
            binary,
            root,
            "changing_leaf_beside_shared_aggregate",
            chain_sizes,
            f"SELECT y.k AS yk, SUM(a.v) AS s, COUNT(*) AS n {chain} GROUP BY y.k",
            chain_shapes,
            {"openivm_delta_y`": (1, 8)},
            plain_tables=True,
        )
        # In N-term order y precedes (a JOIN b), so that join is not shared (it would need its delta twice).
        run_scenario(
            binary,
            root,
            "changing_leaf_before_join_projection",
            chain_sizes,
            f"SELECT a.id AS aid, b.id AS bid, u.v AS uv, y.v AS yv {chain}",
            chain_shapes,
            {base_scans("a"): 2, base_scans("b"): 2},
            plain_tables=True,
        )
        # #252: a subquery leaf must not let the key-domain probe drop the other sources' delta terms.
        run_scenario(
            binary,
            root,
            "subquery_leaf",
            {"a": 40, "b": 40, "u": 40, "y": 40},
            "SELECT y.k AS yk, SUM(s.x) AS sx, COUNT(*) AS n FROM y JOIN u ON u.k = y.id "
            "JOIN (SELECT a.v * 2 AS x, a.v FROM a JOIN b ON a.k = b.id) s ON s.v = u.id GROUP BY y.k",
            {},
            changed_after_compile=["a", "b", "y"],
        )
        # #242: compiled while only a has pending deltas; b changes afterwards and must still be maintained.
        run_scenario(
            binary,
            root,
            "deltas_after_compile",
            {"a": 40, "b": 40, "c": 40},
            "SELECT c.k, SUM(a.v) AS s, COUNT(*) AS n FROM a JOIN b ON a.k = b.id JOIN c ON a.v = c.id " "GROUP BY c.k",
            {"a": GENERAL, "b": GENERAL, "c": GENERAL},
            changed_before_compile=["a"],
            changed_after_compile=["b"],
        )
        run_scenario(
            binary,
            root,
            "ambiguous_source_fact",
            {"a": 40},
            "SELECT x.id, SUM(y.v) AS s, COUNT(*) AS n FROM main.a x JOIN other.a y ON x.k = y.id GROUP BY x.id",
            {"a": UNCHANGED},
            extra_setup="CREATE SCHEMA other; CREATE TABLE other.a AS SELECT * FROM main.a;",
            changed_after_compile=["other.a"],
        )
        # A lossy key cast (INTEGER to FLOAT merges 16777216 and 16777217) disables FK pruning: the insert-only
        # parent 16777217 matches the unchanged child row 16777216, so its delta term must survive.
        run_scenario(
            binary,
            root,
            "lossy_cast_fk",
            {"a": 10, "b": 10},
            "SELECT a.id, COUNT(*) AS n FROM a JOIN b ON CAST(a.k AS FLOAT) = CAST(b.id AS FLOAT) GROUP BY a.id",
            {"a": UNCHANGED, "b": "INSERT_ONLY"},
            plain_tables=True,
            extra_setup="INSERT INTO b VALUES (16777216, 0, 0);\n"
            "INSERT INTO a VALUES (500, 16777216, 1);\n"
            "PRAGMA openivm_declare_rely_fk('a', 'k', 'b', 'id');",
            after_compile_sql="INSERT INTO b VALUES (16777217, 0, 0);",
        )
        run_distinct_repair(binary, root / "distinct_repair.db")


if __name__ == "__main__":
    main()
