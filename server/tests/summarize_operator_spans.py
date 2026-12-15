"""Summarize DuckDB 2.0.4 worker profiles offline.

python3 summarize_operator_spans.py [input.jsonl] > summary.json
Each line contains query (integer), node, stage, attempt, nullable start_us and
a profile object. With no input file, read stdin. No server or SDK is required.

Operator times are epoch microseconds. start_ms and end_ms are offsets from
the earliest observed start in the query. A negative gap_ms means overlap
with an earlier stage. Clock skew affects these cross-machine comparisons.
Per-node span covers the first through last observation, including waits.
statement_ms sums query.total_time per worker even without operator timestamps.
CPU is DuckDB's operator timing in seconds converted to milliseconds. Counts
are totals across workers. Position is a zero-based path through the plan.
Nodes above 1.5 times the median of at least three workers are flagged.
"""

import json
import math
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path


# Operator names and extra_info can contain user data. Only emit known physical types.
TYPES = frozenset("""
ORDER_BY LIMIT STREAMING_LIMIT LIMIT_PERCENT TOP_N WINDOW UNNEST UNGROUPED_AGGREGATE HASH_GROUP_BY
PERFECT_HASH_GROUP_BY PARTITIONED_AGGREGATE LIMITED_DISTINCT FILTER PROJECTION COPY_TO_FILE
BATCH_COPY_TO_FILE RESERVOIR_SAMPLE STREAMING_SAMPLE STREAMING_WINDOW PIVOT TABLE_SCAN DUMMY_SCAN
COLUMN_DATA_SCAN CHUNK_SCAN RECURSIVE_CTE_SCAN RECURSIVE_RECURRING_CTE_SCAN CTE_SCAN DELIM_SCAN
EXPRESSION_SCAN POSITIONAL_SCAN BLOCKWISE_NL_JOIN NESTED_LOOP_JOIN HASH_JOIN CROSS_PRODUCT
PIECEWISE_MERGE_JOIN IE_JOIN LEFT_DELIM_JOIN RIGHT_DELIM_JOIN POSITIONAL_JOIN ASOF_JOIN UNION
RECURSIVE_CTE RECURSIVE_KEY_CTE CTE INSERT BATCH_INSERT CREATE_TABLE_AS BATCH_CREATE_TABLE_AS
EMPTY_RESULT INOUT_FUNCTION RESULT_COLLECTOR RECURSIVE_KEY_JOIN
""".split())
COUNTS = ("intermediate_rows", "intermediate_size_bytes", "rows_scanned", "bytes_scanned", "row_groups_scanned")
LABELS = {
    "node": r"coordinator|node-[a-z]|(?:worker|node|n|w)?[-_]?[0-9]{1,6}",
    "stage": r"[A-Z]|(?:stage|s)?[-_]?[0-9]{1,6}|scan|exchange|gather|aggregate|join|final|write",
    "attempt": r"[0-9]{1,6}",
}


def label(*, field, value, aliases):
    if type(value) is int or (isinstance(value, str) and re.fullmatch(pattern=LABELS[field], string=value)):
        return value
    if not isinstance(value, str):
        raise ValueError
    names = aliases[field]
    return names.setdefault(value, f"anonymous-{field}-{len(names) + 1}")


def count(value):
    return value if type(value) is int and 0 <= value < 2**64 else None


def micros(seconds):
    if type(seconds) in (int, float) and 0 <= seconds < 1e12:
        return round(number=seconds * 1_000_000)
    return None


def distribution(values):
    if not values:
        return None
    middle = statistics.median(data=values.values())
    slowest = max(values, key=values.get)
    low, high = min(values.values()), values[slowest]
    return {"n": len(values), "min": low / 1000, "median": middle / 1000, "max": high / 1000,
            "spread": (high - low) / 1000, "max_node": slowest, "sum": sum(values.values()) / 1000,
            "outliers": [node for node, us in values.items() if len(values) >= 3 and us > 1.5 * middle]}


class Group:
    """Combine repeated fragments on a worker before comparing workers."""

    def __init__(self):
        self.nodes = set()
        self.starts = {}
        self.ends = {}
        self.cpu = defaultdict(int)
        self.totals = defaultdict(int)

    def add(self, *, node, start, end, cpu, metrics):
        self.nodes.add(node)
        if start is not None:
            self.starts[node] = min(self.starts.get(node, start), start)
        if end is not None and (start is None or end >= start):
            self.ends[node] = max(self.ends.get(node, end), end)
        if cpu is not None:
            self.cpu[node] += cpu
        for field in COUNTS:
            value = count(value=metrics.get(field))
            if value is not None:
                self.totals[field] += value

    def report(self, *, origin):
        spans = {n: self.ends[n] - t for n, t in self.starts.items() if n in self.ends and self.ends[n] >= t}
        return {"nodes": len(self.nodes),
                "start_ms": (min(self.starts.values()) - origin) / 1000 if self.starts else None,
                "end_ms": (max(self.ends.values()) - origin) / 1000 if self.ends and origin != math.inf else None,
                "span_ms": distribution(values=spans), "cpu_ms": distribution(values=self.cpu),
                **self.totals}


def operators(*, items, path=()):
    if not isinstance(items, list):
        raise ValueError
    for i, op in enumerate(iterable=items):
        if not isinstance(op, dict):
            raise ValueError
        position = (*path, i)
        kind = op.get("type")
        yield (position, kind if isinstance(kind, str) and kind in TYPES else "OTHER"), op
        yield from operators(items=op.get("children", []), path=position)


class Stage:
    def __init__(self):
        self.statements = Group()
        self.durations = defaultdict(int)
        self.operators = defaultdict(Group)

    def add(self, *, node, start, profile):
        query = profile.get("query", {})
        if not isinstance(query, dict):
            raise ValueError
        duration = micros(seconds=query.get("total_time"))
        if duration is not None:
            self.durations[node] += duration
        io = profile.get("io")
        if isinstance(io, dict):
            read = count(value=io.get("total_bytes_read"))
            if read is not None:
                self.statements.totals["bytes_read"] += read
        starts, ends, timings = [], [], []
        for position, op in operators(items=profile.get("operator", [])):
            first, last = count(value=op.get("first_start_us")), count(value=op.get("last_end_us"))
            cpu = micros(seconds=op.get("timing", op.get("cpu_time")))
            self.operators[position].add(node=node, start=first, end=last, cpu=cpu, metrics=op)
            if first is not None:
                starts.append(first)
            if last is not None and (first is None or last >= first):
                ends.append(last)
            timings.append(cpu)
        if start is not None:
            starts.append(start)
        cpu = micros(seconds=query.get("cpu_time"))
        if cpu is None and timings and None not in timings:
            cpu = sum(timings)
        metrics = {field: query.get(f"total_{field}") for field in COUNTS}
        self.statements.add(node=node, start=min(starts, default=None), end=max(ends, default=None),
                            cpu=cpu, metrics=metrics)


def summarize(lines):
    aliases = defaultdict(dict)
    queries = defaultdict(lambda: defaultdict(Stage))
    for i, line in enumerate(iterable=lines, start=1):
        if not line.strip():
            continue
        try:
            row = json.loads(s=line)
            if not isinstance(row, dict) or type(row.get("query")) is not int or not isinstance(row.get("profile"), dict):
                raise ValueError
            node, stage, attempt = (label(field=k, value=row[k], aliases=aliases) for k in ("node", "stage", "attempt"))
            queries[row["query"]][stage, attempt].add(node=node, start=count(value=row.get("start_us")),
                                                     profile=row["profile"])
        except (KeyError, ValueError, TypeError, RecursionError):
            raise ValueError(f"Invalid profile record on line {i}") from None

    output = []
    for query, stages in sorted(queries.items()):
        def first(item):
            return min(item[1].statements.starts.values(), default=math.inf)

        origin = min(first(item=item) for item in stages.items())
        frontier = None
        ordered = []
        for (stage, attempt), group in sorted(stages.items(), key=first):
            details = group.statements.report(origin=origin)
            start, end = details["start_ms"], details["end_ms"]
            gap = round(number=start - frontier, ndigits=3) if start is not None and frontier is not None else None
            if end is not None:
                frontier = end if frontier is None else max(frontier, end)
            ops = [{"position": ".".join(map(str, path)), "type": kind, **op.report(origin=origin)}
                   for (path, kind), op in sorted(group.operators.items())]
            ordered.append({"stage": stage, "attempt": attempt, "gap_ms": gap, **details,
                            "statement_ms": distribution(values=group.durations), "operators": ops})
        output.append({"query": query, "stages": ordered})
    return {"queries": output}


def main():
    if len(sys.argv) > 2 or sys.argv[1:] in (["-h"], ["--help"]):
        print(__doc__)
        return int(len(sys.argv) > 2)
    try:
        if sys.argv[1:] and sys.argv[1] != "-":
            with Path(sys.argv[1]).open(mode="rb") as source:
                report = summarize(lines=source)
        else:
            report = summarize(lines=sys.stdin.buffer)
        print(json.dumps(obj=report, allow_nan=False, indent=2))
    except OSError:
        print("Cannot read or write profile data", file=sys.stderr)
        return 1
    except ValueError as error:
        print(str(object=error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
