#!/usr/bin/env python3
"""PGM vs btree vs seq-scan benchmark for the pgm_date extension.

Drives psql and pgbench against a disposable cluster (PGHOST/PGPORT) and
writes raw and summarised measurements to bench/results/<run>/:

  queries.csv  one row per measured query execution (server-side
               EXPLAIN ANALYZE execution time, plan node, buffers)
  summary.csv  median / p95 per dataset x index config x query type
  builds.csv   CREATE INDEX wall time (each build repeated), sizes, model stats
  lookups.csv  pgbench: repeated random-date lookups (client-side latency)
  writes.csv   pgbench: single-row INSERT / UPDATE latency per index config
  delta.csv    pgm query time as un-merged delta entries accumulate
  env.json     versions and settings

Every table holds exactly one index under test (plus, for write tests, a
btree on id needed to find rows), so candidate indexes never compete.

Usage: PGHOST=... PGPORT=... bench/run_bench.py [--quick] [--real-csv FILE]
"""
import argparse
import csv
import datetime
import json
import os
import random
import re
import statistics
import subprocess
import sys
import tempfile

BIN = os.environ.get("PGBIN", "/usr/pgsql-18/bin")
DB = "pgmbench"
EPOCH = datetime.date(2000, 1, 1)

# name -> (rows, SQL expression for d; random() is seeded per dataset)
DATASETS = {
    # recent-heavy like medsafety (dates CURRENT_DATE - n over 3341 days),
    # with 1% of rows on a single load-day spike
    "skew_10k": (10_000, "skew"),
    "skew_1m": (1_000_000, "skew"),
    "skew_10m": (10_000_000, "skew"),
    "uniform_1m": (1_000_000, "uniform"),
    "dup_1m": (1_000_000, "dup"),
    "sparse_1m": (1_000_000, "sparse"),
}
DATE_EXPR = {
    "skew": "CASE WHEN random() < 0.01 THEN DATE '2026-10-30' "
            "ELSE DATE '2026-10-30' - floor(3341 * random() ^ 2)::int END",
    "uniform": "DATE '2017-09-06' + floor(random() * 3342)::int",
    "dup": "DATE '2026-01-01' + floor(random() * 50)::int",
    "sparse": "DATE '0001-01-01' + floor(random() * 3652058)::int",
}
CONFIGS = ["seq", "btree", "pgm16", "pgm64", "pgm128"]
# query type -> (repetitions, range length in days or None for equality)
QUERIES = {
    "eq_hit": (200, 0),
    "eq_miss": (200, 0),
    "dup_hot": (20, 0),
    "range_7d": (100, 7),
    "range_90d": (30, 90),
    "range_3y": (10, 1096),
}


def psql(sql, db=DB, quiet=True):
    args = [f"{BIN}/psql", "-X", "-At", "-v", "ON_ERROR_STOP=1", "-d", db]
    if quiet:
        args.insert(2, "-q")
    r = subprocess.run(args, input=sql, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"psql failed:\n{sql[:500]}\n{r.stderr}")
    return r.stdout


def index_sql(cfg, table="t"):
    if cfg == "btree":
        return f"CREATE INDEX {table}_idx ON {table} (d)"
    if cfg.startswith("pgm"):
        return f"CREATE INDEX {table}_idx ON {table} USING pgm (d) WITH (epsilon = {cfg[3:]})"
    return None


def load_dataset(name, real_csv):
    psql(f"DROP TABLE IF EXISTS t; CREATE TABLE t (id int, d date, pad int) "
         f"WITH (autovacuum_enabled = off);")
    if name == "real_120":
        psql(f"\\copy t (id, d) FROM '{real_csv}' CSV\nUPDATE t SET pad = id;")
    else:
        rows, kind = DATASETS[name]
        psql(f"SELECT setseed(0.42); INSERT INTO t SELECT i, {DATE_EXPR[kind]}, i "
             f"FROM generate_series(1, {rows}) i;")
    psql("VACUUM ANALYZE t;")


def to_date(days):
    return (EPOCH + datetime.timedelta(days=days)).isoformat()


def make_params(rng):
    """Same random parameters for every index config of a dataset."""
    rows = psql("SELECT d - DATE '2000-01-01', count(*) FROM t GROUP BY d ORDER BY d;")
    counts = {int(a): int(b) for a, b in (l.split("|") for l in rows.split())}
    keys = sorted(counts)
    lo, hi = keys[0], keys[-1]
    dmin = (datetime.date(1, 1, 1) - EPOCH).days       # Python's date range
    dmax = (datetime.date(9999, 12, 31) - EPOCH).days
    hot = max(keys, key=lambda k: counts[k])
    params = {}
    for q, (n, length) in QUERIES.items():
        if q == "eq_hit":
            vals = [(k, k) for k in rng.choices(keys, k=n)]
        elif q == "eq_miss":
            vals = []
            while len(vals) < n:
                k = rng.randint(max(lo - 365, dmin), min(hi + 365, dmax))
                if k not in counts:
                    vals.append((k, k))
        elif q == "dup_hot":
            vals = [(hot, hot)] * n
        else:
            vals = []
            for _ in range(n):
                a = rng.randint(lo, max(lo, hi - length + 1))
                vals.append((a, a + length - 1))
        params[q] = [(to_date(a), to_date(b)) for a, b in vals]
    return params, len(keys), counts[hot]


def run_queries(params, dataset, cfg, out, table="t"):
    """Warm-up pass, then one measured pass; one psql session per pass."""
    lines = []
    for q, vals in params.items():
        for a, b in vals:
            pred = f"d = '{a}'" if a == b else f"d BETWEEN '{a}' AND '{b}'"
            lines.append(f"SELECT '{q}', bench_explain($q$SELECT count(pad) FROM {table} WHERE {pred}$q$);")
    sql = "\n".join(lines) + "\n"
    psql(sql)  # warm-up
    for line in psql(sql).splitlines():
        q, plan_json = line.split("|", 1)
        plan = json.loads(plan_json)[0]
        node = plan["Plan"]
        while node.get("Plans") and node["Node Type"] in ("Aggregate", "Bitmap Heap Scan"):
            node = node["Plans"][0]
        out.append({
            "dataset": dataset, "config": cfg, "query": q,
            "exec_ms": plan["Execution Time"], "plan_ms": plan["Planning Time"],
            "plan_node": node["Node Type"], "index": node.get("Index Name", ""),
            "rows": plan["Plan"]["Plans"][0]["Actual Rows"] if plan["Plan"].get("Plans") else "",
            "shared_hit": plan["Plan"].get("Shared Hit Blocks", 0),
            "shared_read": plan["Plan"].get("Shared Read Blocks", 0),
        })


def timed(sql):
    out = psql("\\timing on\n" + sql + "\n", quiet=False)
    return sum(float(m) for m in re.findall(r"Time: ([0-9.]+) ms", out))


def build_index(dataset, cfg, builds, repeats):
    times = []
    for _ in range(repeats):
        psql("DROP INDEX IF EXISTS t_idx; CHECKPOINT;")
        times.append(timed(index_sql(cfg) + ";"))
    size = int(psql("SELECT pg_relation_size('t_idx');"))
    row = {"dataset": dataset, "config": cfg, "build_ms_median": statistics.median(times),
           "build_ms_all": " ".join(f"{t:.1f}" for t in times), "index_bytes": size,
           "table_bytes": int(psql("SELECT pg_relation_size('t');"))}
    if cfg.startswith("pgm"):
        s = psql("SELECT n_keys, n_tids, n_segments, model_height, model_bytes, model_pages, "
                 "key_pages, posting_pages, total_pages FROM pgm_index_stats('t_idx');")
        keys = ["n_keys", "n_tids", "n_segments", "model_height", "model_bytes", "model_pages",
                "key_pages", "posting_pages", "total_pages"]
        row.update(dict(zip(keys, map(int, s.strip().split("|")))))
    builds.append(row)


def pgbench(script, seconds, clients=1, prepared=True):
    """Run pgbench with per-transaction logging; returns latencies in ms and tps."""
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "s.sql")
        with open(path, "w") as f:
            f.write(script)
        args = [f"{BIN}/pgbench", "-n", "-c", str(clients), "-j", str(clients), "-T", str(seconds),
                "-l", "--log-prefix", os.path.join(tmp, "log"), "-f", path, DB]
        if prepared:
            args[1:1] = ["-M", "prepared"]
        r = subprocess.run(args, capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f"pgbench failed:\n{r.stdout}\n{r.stderr}")
        tps = float(re.search(r"tps = ([0-9.]+)", r.stdout).group(1))
        lat = []
        for fn in os.listdir(tmp):
            if fn.startswith("log"):
                with open(os.path.join(tmp, fn)) as f:
                    lat += [int(l.split()[2]) / 1000.0 for l in f]
    return lat, tps


def pct(values, p):
    v = sorted(values)
    return v[min(len(v) - 1, int(round(p / 100.0 * (len(v) - 1))))]


def summarize(rows):
    groups = {}
    for r in rows:
        groups.setdefault((r["dataset"], r["config"], r["query"]), []).append(r)
    out = []
    for (ds, cfg, q), rs in groups.items():
        t = [r["exec_ms"] for r in rs]
        nodes = sorted({f'{r["plan_node"]}' for r in rs})
        out.append({"dataset": ds, "config": cfg, "query": q, "n": len(rs),
                    "median_ms": round(statistics.median(t), 4), "p95_ms": round(pct(t, 95), 4),
                    "mean_rows": round(statistics.mean(float(r["rows"] or 0) for r in rs), 1),
                    "mean_shared_hit": round(statistics.mean(r["shared_hit"] for r in rs), 1),
                    "mean_shared_read": round(statistics.mean(r["shared_read"] for r in rs), 1),
                    "plan_nodes": "/".join(nodes)})
    return out


def write_csv(path, rows):
    if not rows:
        return
    keys = []
    for r in rows:
        keys += [k for k in r if k not in keys]
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true", help="small datasets only, short pgbench runs")
    ap.add_argument("--real-csv", help="id,date CSV of the real diagnosis table")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "results"))
    args = ap.parse_args()

    run = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = os.path.join(args.out, run + ("-quick" if args.quick else ""))
    os.makedirs(outdir)
    secs = 3 if args.quick else 10
    datasets = (["real_120"] if args.real_csv else []) + list(DATASETS)
    if args.quick:
        datasets = [d for d in datasets if d in ("real_120", "skew_10k", "skew_1m")]

    psql(f"DROP DATABASE IF EXISTS {DB};", db="postgres")
    psql(f"CREATE DATABASE {DB};", db="postgres")
    psql("""CREATE EXTENSION pgm_date;
CREATE FUNCTION bench_explain(q text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE r json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON) ' || q INTO r;
    RETURN r;
END $$;""")

    env = {"run": run, "server": psql("SELECT version();").strip(),
           "settings": dict(l.split("|") for l in psql(
               "SELECT name, setting FROM pg_settings WHERE name IN ('shared_buffers', 'work_mem', "
               "'effective_cache_size', 'random_page_cost', 'jit', 'max_parallel_workers_per_gather', "
               "'block_size');").split()),
           "cpu": subprocess.run(["sh", "-c", "grep -m1 'model name' /proc/cpuinfo | cut -d: -f2"],
                                 capture_output=True, text=True).stdout.strip(),
           "datasets": {}}

    queries, builds, lookups, writes, delta = [], [], [], [], []
    for ds in datasets:
        print(f"== {ds}", flush=True)
        load_dataset(ds, args.real_csv)
        rng = random.Random(f"{ds}-params")
        params, n_keys, hot_rows = make_params(rng)
        lo_hi = psql("SELECT min(d), max(d), count(*) FROM t;").strip().split("|")
        env["datasets"][ds] = {"rows": int(lo_hi[2]), "distinct_dates": n_keys, "min": lo_hi[0],
                               "max": lo_hi[1], "hot_date_rows": hot_rows,
                               "table_bytes": int(psql("SELECT pg_relation_size('t');"))}
        for cfg in CONFIGS:
            print(f"   {cfg}", flush=True)
            psql("DROP INDEX IF EXISTS t_idx;")
            if cfg != "seq":
                build_index(ds, cfg, builds, 1 if args.quick or ds == "real_120" else 3)
            run_queries(params, ds, cfg, queries)

            if ds in ("skew_1m", "skew_10m"):
                # repeated random-date lookups (hits and misses), client side
                span = env["datasets"][ds]
                script = (f"\\set off random(0, {(datetime.date.fromisoformat(span['max']) - datetime.date.fromisoformat(span['min'])).days})\n"
                          f"SELECT count(pad) FROM t WHERE d = DATE '{span['min']}' + :off::int;\n")
                lat, tps = pgbench(script, secs)
                lookups.append({"dataset": ds, "config": cfg, "clients": 1, "tps": tps, "n": len(lat),
                                "median_ms": round(statistics.median(lat), 4),
                                "p95_ms": round(pct(lat, 95), 4)})

            if ds == "skew_1m" and cfg != "seq":
                # single-row INSERT / UPDATE latency with this index (plus a btree on id)
                psql("DROP TABLE IF EXISTS w; CREATE TABLE w AS SELECT * FROM t; "
                     "CREATE INDEX w_id ON w (id); " + index_sql(cfg, "w") + "; VACUUM ANALYZE w; "
                     "CREATE SEQUENCE IF NOT EXISTS w_seq START 2000000;")
                for kind, script in (
                        ("insert", "\\set off random(0, 3340)\n"
                                   "INSERT INTO w VALUES (nextval('w_seq'), DATE '2026-10-30' - :off::int, 0);\n"),
                        ("update", "\\set id random(1, 1000000)\n"
                                   "UPDATE w SET d = d + 1 WHERE id = :id;\n")):
                    lat, tps = pgbench(script, secs)
                    writes.append({"dataset": ds, "config": cfg, "op": kind, "tps": tps, "n": len(lat),
                                   "median_ms": round(statistics.median(lat), 4),
                                   "p95_ms": round(pct(lat, 95), 4)})
                psql("DROP TABLE w; DROP SEQUENCE w_seq;")

        if ds == "skew_1m":
            # query cost as un-merged inserts accumulate (pgm delta vs btree)
            for cfg in ("btree", "pgm64"):
                psql("DROP TABLE IF EXISTS w; CREATE TABLE w AS SELECT * FROM t; "
                     + index_sql(cfg, "w") + "; VACUUM ANALYZE w;")
                added = 0
                for target in (0, 1_000, 10_000, 100_000):
                    psql(f"SELECT setseed(0.7); INSERT INTO w SELECT 3000000 + i, "
                         f"DATE '2026-10-30' - floor(3341 * random() ^ 2)::int, 0 "
                         f"FROM generate_series({added + 1}, {target}) i; ANALYZE w;")
                    added = target
                    sub = {"eq_hit": params["eq_hit"][:100], "range_7d": params["range_7d"][:50]}
                    tmp = []
                    run_queries(sub, ds, cfg, tmp, table="w")
                    size = int(psql("SELECT pg_relation_size('w_idx');"))
                    for r in summarize(tmp):
                        r.update(inserted=target, index_bytes=size)
                        delta.append(r)
                psql("DROP TABLE w;")

    write_csv(os.path.join(outdir, "queries.csv"), queries)
    write_csv(os.path.join(outdir, "summary.csv"), summarize(queries))
    write_csv(os.path.join(outdir, "builds.csv"), builds)
    write_csv(os.path.join(outdir, "lookups.csv"), lookups)
    write_csv(os.path.join(outdir, "writes.csv"), writes)
    write_csv(os.path.join(outdir, "delta.csv"), delta)
    with open(os.path.join(outdir, "env.json"), "w") as f:
        json.dump(env, f, indent=2)
    print(f"results in {outdir}")


if __name__ == "__main__":
    main()
