# pgm_date

A PostgreSQL 18 index access method, `pgm`, for one `date` or `int4` column. The index uses a
[PGM-index](https://github.com/gvinciguerra/PGM-index), a learned
piecewise-linear model, to find keys. It is stored in ordinary index pages, written
through the buffer manager, and WAL-logged.

```sql
CREATE EXTENSION pgm_date;
CREATE INDEX diagnosis_date_pgm ON diagnosis USING pgm (dateofdiagnosis);
-- optional error bound: 16, 32, 64 (default), 128, 256
CREATE INDEX ... USING pgm (dateofdiagnosis) WITH (epsilon = 16);
-- int4 keys work the same way; UNIQUE is enforced
CREATE UNIQUE INDEX drug_id_pgm ON drug USING pgm (drug_id);
SELECT * FROM pgm_index_stats('diagnosis_date_pgm');   -- segments, pages, delta size
```

Status: an experimental prototype. It is not installed on the production `medsafety` database.

## How it works

- **Storage.** The build sorts `(key, heap TID)` (the key is a date or an int4, both 4-byte integers) and writes:
  - a metapage
  - the PGM segments
  - the sorted array of distinct keys, each with the start of its TID run
  - the TIDs grouped by key

  Each key appears once, however many rows share it.
- **Search.** The model predicts where a date sits in the distinct-date array, within ±ε positions. A binary search over that window, checked against its neighbours, finds the exact position. The matching TIDs are one contiguous run. Results are exact, so the heap recheck is off.
- **Inserts** go to an append-only delta chain, which every scan also reads. `REINDEX` (or `REINDEX CONCURRENTLY`) merges the delta into a new base.
- **VACUUM** invalidates dead TIDs in place. Pages are only reclaimed by REINDEX.
- **Recovery and replication** use the bulk-write full-page images written at build, plus generic WAL records for inserts and VACUUM.

Design and rationale: `../docs/pgm_architecture.md`. Measurements: `../docs/pgm_benchmark.md`.

## Supported

| Feature | Supported? |
|---|---|
| Key types | `date` (`date_pgm_ops`) and `int4` (`int4_pgm_ops`); both are default opclasses |
| Operators | `=`, `<`, `<=`, `>`, `>=` on same-type keys, AND-ed in any combination |
| `UNIQUE` | `CREATE UNIQUE INDEX`, also partial and concurrent. Duplicate inserts wait for an open transaction and re-check; `ON CONFLICT` works. A unique index can be the target of a foreign key |
| Scan types | Index scans and bitmap scans |
| Index kinds | Partial, expression (date-valued), unlogged, temporary and partitioned indexes |
| Maintenance | `CREATE INDEX CONCURRENTLY` and `REINDEX [CONCURRENTLY]` |
| NULLs | Not indexed. `IS NULL` never uses the index |
| Not supported | Backing a `PRIMARY KEY` or `UNIQUE` constraint (PostgreSQL only allows btree there, so `ADD CONSTRAINT ... USING INDEX` fails), deferrable uniqueness, `NULLS NOT DISTINCT`, other integer types (`bigint`, `smallint`), multicolumn, `INCLUDE`, ordered output (`ORDER BY`), backward scans, index-only scans, parallel scans, `CLUSTER`, and cross-type comparisons (e.g. `date > timestamp`; cast to `date`) |

## Build, install, test

This needs `postgresql18-devel` and g++ (C++17). `with_llvm=no` is required because the PGDG build expects clang for JIT bitcode.

```sh
make with_llvm=no
make with_llvm=no install                 # system install (needs root), or:
make with_llvm=no install DESTDIR=$STAGE  # staging dir for a private cluster, using
                                          # extension_control_path / dynamic_library_path
make -C test check                        # PGM core unit tests (no server needed)
make with_llvm=no installcheck PGHOST=... PGPORT=... PGM_STAGE=$STAGE
                                          # pg_regress + isolation + TAP (standby, crash recovery)
PGHOST=... PGPORT=... test/stress.sh 90 16    # concurrency stress
PGHOST=... PGPORT=... test/stress_unique.sh 40 16   # unique-index stress (IDX_AM=btree for a control)
PGHOST=... PGPORT=... bench/run_bench.py --real-csv FILE   # benchmark, date keys
PGHOST=... PGPORT=... bench/run_bench_int4.py              # benchmark, unique int4 keys
```

## Third-party code

`../third_party/PGM-index` is pinned at commit `c6fcf3d` and used unmodified. Only its headers are compiled in. It is licensed under Apache-2.0 (see its `LICENSE`).
