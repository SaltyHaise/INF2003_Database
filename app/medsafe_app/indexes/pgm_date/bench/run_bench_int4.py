#!/usr/bin/env python3
"""PGM vs btree on unique int4 keys (the drug_id case) for pgm_date.

Complements run_bench.py, whose date datasets have only ~3,300 distinct keys.
Here every key is distinct, and the heap is either in key order (like an
identity column) or shuffled, so the two cases the date benchmark could not
separate are measured. Results go to bench/results/int4-<run>/.

  queries.csv  EXPLAIN ANALYZE execution time per query (as run_bench.py)
  summary.csv  median / p95 per dataset x config x query
  builds.csv   CREATE INDEX time and sizes
  lookups.csv  pgbench: random existing-key lookups, 1 client, prepared
  inserts.csv  pgbench: single-row INSERT into a UNIQUE index, per config
  env.json     versions, settings, dataset facts

All runs are warm-cache (shared_buffers holds every table). Nothing here is
estimated: the tables in docs/pgm_benchmark.md are copied from these CSVs.

Usage: PGHOST=... PGPORT=... bench/run_bench_int4.py [--rows N] [--secs S]
"""
import argparse
import datetime
import json
import os
import random
import statistics
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_bench as rb  # noqa: E402  (psql, pgbench, timed, pct, write_csv, summarize)

# name -> SQL/pgbench expression of the row number i (None: keys 1..N shuffled)
SHAPES = {
    "seq": "{i}",                                         # consecutive, heap in key order
    "gap": "{i} * 4 + ({i} * 7919) % 3",                  # small gaps, heap in key order
    "blocky": "{i} + ({i} / 1000) * 100000",              # runs of 1000 with jumps of 100000
    "shuffled": None,                                     # keys 1..N, random heap order
}
CONFIGS = ["seq", "btree", "pgm16", "pgm64", "pgm256"]
QUERIES = {"eq_hit": (200, 0), "range_100": (100, 100), "range_10k": (30, 10_000),
           "range_100k": (10, 100_000)}


def index_sql(cfg, table="t", unique=False):
    u = "UNIQUE " if unique else ""
    if cfg == "btree":
        return f"CREATE {u}INDEX {table}_idx ON {table} (k)"
    return f"CREATE {u}INDEX {table}_idx ON {table} USING pgm (k) WITH (epsilon = {cfg[3:]})"


def load(name, n):
    rb.psql("DROP TABLE IF EXISTS t; CREATE TABLE t (k int, pad int) WITH (autovacuum_enabled = off);")
    expr = SHAPES[name]
    if expr is None:
        rb.psql(f"SELECT setseed(0.42); INSERT INTO t SELECT k::int, k::int FROM "
                f"generate_series(1, {n}) k ORDER BY random();")
    else:
        e = expr.format(i="i")
        rb.psql(f"INSERT INTO t SELECT ({e})::int, i::int FROM generate_series(1::bigint, {n}) i;")
    rb.psql("VACUUM ANALYZE t;")


def params(rng, n_sample=200):
    keys = [int(x) for x in rb.psql(
        f"SELECT setseed(0.7); SELECT k FROM t TABLESAMPLE SYSTEM (1) LIMIT 5000;").split()
        if x.lstrip('-').isdigit()]
    hi = int(rb.psql("SELECT max(k) FROM t;"))
    p = {}
    for q, (reps, length) in QUERIES.items():
        if q == "eq_hit":
            p[q] = [(k, k) for k in rng.choices(keys, k=reps)]
        else:
            p[q] = [(a, a + length - 1) for a in rng.choices(keys, k=reps)]
    return p, hi


def run_queries(p, dataset, cfg, out):
    lines = []
    for q, vals in p.items():
        for a, b in vals:
            pred = f"k = {a}" if a == b else f"k BETWEEN {a} AND {b}"
            lines.append(f"SELECT '{q}', bench_explain($q$SELECT count(pad) FROM t WHERE {pred}$q$);")
    sql = "\n".join(lines) + "\n"
    rb.psql(sql)                       # warm-up
    for line in rb.psql(sql).splitlines():
        q, plan_json = line.split("|", 1)
        plan = json.loads(plan_json)[0]
        node = plan["Plan"]
        while node.get("Plans") and node["Node Type"] in ("Aggregate", "Bitmap Heap Scan"):
            node = node["Plans"][0]
        out.append({"dataset": dataset, "config": cfg, "query": q,
                    "exec_ms": plan["Execution Time"], "plan_ms": plan["Planning Time"],
                    "plan_node": node["Node Type"],
                    "rows": plan["Plan"]["Plans"][0]["Actual Rows"] if plan["Plan"].get("Plans") else "",
                    "shared_hit": plan["Plan"].get("Shared Hit Blocks", 0),
                    "shared_read": plan["Plan"].get("Shared Read Blocks", 0)})


def build(dataset, cfg, builds, repeats):
    times = []
    for _ in range(repeats):
        rb.psql("DROP INDEX IF EXISTS t_idx; CHECKPOINT;")
        times.append(rb.timed(index_sql(cfg) + ";"))
    row = {"dataset": dataset, "config": cfg, "build_ms_median": statistics.median(times),
           "build_ms_all": " ".join(f"{t:.1f}" for t in times),
           "index_bytes": int(rb.psql("SELECT pg_relation_size('t_idx');")),
           "table_bytes": int(rb.psql("SELECT pg_relation_size('t');"))}
    if cfg.startswith("pgm"):
        keys = ["n_keys", "n_segments", "model_height", "model_bytes", "key_pages", "posting_pages"]
        s = rb.psql(f"SELECT {', '.join(keys)} FROM pgm_index_stats('t_idx');")
        row.update(dict(zip(keys, map(int, s.strip().split("|")))))
    builds.append(row)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", type=int, default=10_000_000)
    ap.add_argument("--secs", type=int, default=10)
    ap.add_argument("--shapes", default=",".join(SHAPES))
    a = ap.parse_args()
    run = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results", f"int4-{run}")
    os.makedirs(outdir)

    rb.psql(f"DROP DATABASE IF EXISTS {rb.DB};", db="postgres")
    rb.psql(f"CREATE DATABASE {rb.DB};", db="postgres")
    rb.psql("""CREATE EXTENSION pgm_date;
CREATE FUNCTION bench_explain(q text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE r json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON) ' || q INTO r;
    RETURN r;
END $$;""")
    env = {"run": run, "rows": a.rows, "server": rb.psql("SELECT version();").strip(),
           "settings": dict(l.split("|") for l in rb.psql(
               "SELECT name, setting FROM pg_settings WHERE name IN ('shared_buffers', 'work_mem', "
               "'random_page_cost', 'jit', 'max_parallel_workers_per_gather', 'block_size');").split()),
           "datasets": {}}
    queries, builds, lookups, inserts = [], [], [], []

    for ds in a.shapes.split(","):
        print(f"== {ds}", flush=True)
        load(ds, a.rows)
        p, hi = params(random.Random(f"{ds}-int4"))
        corr = float(rb.psql("SELECT correlation FROM pg_stats WHERE tablename='t' AND attname='k';"))
        env["datasets"][ds] = {"rows": a.rows, "max_key": hi, "heap_correlation": corr,
                               "table_bytes": int(rb.psql("SELECT pg_relation_size('t');"))}
        for cfg in CONFIGS:
            print(f"   {cfg}", flush=True)
            rb.psql("DROP INDEX IF EXISTS t_idx;")
            if cfg != "seq":
                build(ds, cfg, builds, 3)
            run_queries(p, ds, cfg, queries)
            # random point lookups of existing keys, as a client would send them
            # the key is computed by pgbench (64-bit); SQL would overflow int4 literals
            e = SHAPES[ds]
            kexpr = ":r" if e is None else e.format(i=":r")
            lat, tps = rb.pgbench(f"\\set r random(1, {a.rows})\n"
                                  f"\\set key {kexpr}\n"
                                  f"SELECT count(pad) FROM t WHERE k = :key;\n", a.secs)
            lookups.append({"dataset": ds, "config": cfg, "tps": tps, "n": len(lat),
                            "median_ms": round(statistics.median(lat), 4),
                            "p95_ms": round(rb.pct(lat, 95), 4)})

    # Single-row INSERT into a UNIQUE index (the check scans the pgm delta).
    load("seq", a.rows // 10)
    for cfg in ("btree", "pgm64"):
        rb.psql("DROP TABLE IF EXISTS w; CREATE TABLE w AS SELECT * FROM t; "
                + index_sql(cfg, "w", unique=True) + "; VACUUM ANALYZE w; "
                "DROP SEQUENCE IF EXISTS w_seq; "
                f"CREATE SEQUENCE w_seq START {a.rows * 10};")
        for phase in ("first", "later"):       # the second run starts with a larger delta
            lat, tps = rb.pgbench("INSERT INTO w VALUES (nextval('w_seq'), 0);\n", a.secs)
            row = {"config": cfg, "phase": phase, "tps": tps, "n": len(lat),
                   "median_ms": round(statistics.median(lat), 4),
                   "p95_ms": round(rb.pct(lat, 95), 4)}
            if cfg.startswith("pgm"):
                row["delta_entries"] = int(rb.psql("SELECT delta_entries FROM pgm_index_stats('w_idx');"))
            inserts.append(row)
    rb.psql("DROP TABLE IF EXISTS w;")

    rb.write_csv(os.path.join(outdir, "queries.csv"), queries)
    rb.write_csv(os.path.join(outdir, "summary.csv"), rb.summarize(queries))
    rb.write_csv(os.path.join(outdir, "builds.csv"), builds)
    rb.write_csv(os.path.join(outdir, "lookups.csv"), lookups)
    rb.write_csv(os.path.join(outdir, "inserts.csv"), inserts)
    with open(os.path.join(outdir, "env.json"), "w") as f:
        json.dump(env, f, indent=2)
    print(f"results in {outdir}")


if __name__ == "__main__":
    main()
