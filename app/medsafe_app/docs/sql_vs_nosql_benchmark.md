# MedSafe: SQL versus MongoDB benchmark results

Run on **29 Nov 2026**, 13:44:31–13:45:45 UTC, with `tools/bench_sql_vs_nosql.py`. These are new measurements of reconstructed report workloads, not recovered output from the report's original experiment. The original benchmark script and raw samples were not available.

## Summary

- **Drug substring search:** the real autocomplete query used a sequential scan without its trigram index and a bitmap scan with it: **0.777 → 0.093 ms** median server execution time. The report's 1.6 → 0.24 ms values were not reproduced.
- **Audit read:** both databases returned the complete document in under 1 ms. MongoDB was faster in all three runs; the reported reversal between runs was not reproduced.
- **Rare-word notes:** indexes clearly helped at 100×. MongoDB text search was about 36–37× faster than its scan; PostgreSQL trigram search was about 74× faster than its scan.
- **Common-phrase notes:** MongoDB text search was only about 2–3% slower than its scan, not about 2.4× slower. PostgreSQL's trigram path was about 7× faster than its scan.
- **Latest labs:** PostgreSQL was faster, but by **2.74–3.06× at 100×**, not the reported 7–9×.

These are single-client, warm-cache read latencies. They do not establish concurrent throughput or a general SQL/NoSQL winner.

## Environment

| Item | Measured environment |
|---|---|
| PostgreSQL | **16.16**, Debian package `16.16-1.pgdg13+1`, x86-64; server OS Debian GNU/Linux 13.8 |
| MongoDB | **8.3.17**, standalone, WiredTiger; server OS Ubuntu 24.04.5 LTS |
| Host | Fedora Linux 44 Workstation, kernel `7.3.6-200.fc44.x86_64`, x86-64 |
| CPU | AMD Ryzen 7 7700, 8 cores / 16 logical CPUs |
| RAM | 33,192,144,896 bytes, approximately 30.91 GiB; no swap in use at measurement start |
| Server processes | Separate rootless Podman 5.8.9 containers, no explicit CPU or RAM limits; local loopback connections |
| Python / drivers | CPython **3.14.10**; psycopg **3.3.9** with binary package; pymongo **4.20.2** |
| PostgreSQL settings | `shared_buffers` 128 MiB, `work_mem` 4 MiB, JIT on, up to 2 parallel workers per gather; default read committed; fsync and synchronous_commit on |

The server versions above come from `SELECT version()` and `MongoClient.server_info()`, not assumptions about image tags. Host scheduling, CPU frequency and background activity were not controlled.

## Setup and correctness checks

Both standard database setup scripts ran on the same day. All **27 PostgreSQL checks** and **23 MongoDB checks** printed **PASS**. The app startup SQL ran successfully, including `pg_trgm` and its name indexes.

The benchmark uses its own PostgreSQL schema, **`bench_sql_nosql`**, and MongoDB database, **`medsafety_benchmark`**. It does not add data to the application's tables or collections. It replaces only those benchmark-owned objects on rerun. For the drug test, the existing app index is dropped inside a transaction and restored by rollback; use isolated test servers because this takes an index lock.

The script verifies:

- copied row/document counts;
- equality of the reconstructed SQL audit and MongoDB audit, normalising timestamp text precision;
- identical note result ID sets for all four search methods;
- identical latest lab documents in both databases;
- unchanged source MongoDB data hash, unchanged 2,202-drug count and restoration of the app's drug trigram index.

All checks passed. No application source rows or documents were changed.

## Data and workload

| Benchmark data | 1× | 100× |
|---|---:|---:|
| Prescription audit parents / documents | 182 | 18,200 |
| Audit alerts | 59 | 5,900 |
| Audit events | 351 | 35,100 |
| Visit notes | 249 | 24,900 |
| Lab results | 458 | 45,800 |

The 18,200 rows represent prescription **audit snapshots** in benchmark tables, not 18,200 new rows in the application's `Prescription` table. Each replica gets new IDs and a separate patient namespace. Note text and lab values/dates stay identical to the source. Therefore a patient still has the same amount of history at 100×; this tests growth in patient count, not a 100-fold increase in one patient's history.

### A. Full prescription audit

Read seed prescription **36**, lisinopril: two alerts and one prescribed event.

- MongoDB: one `find_one` by `_id`, returning the complete document.
- PostgreSQL: `audit`, `audit_alert`, `audit_event`, with primary/foreign keys and `(audit_id, ordinal)` child keys. Correlated `json_agg` subqueries rebuild both ordered arrays without a Cartesian join.
- Header and event fields use typed columns. Optional alert/event properties use JSONB, and the ingredient snapshot remains an array. This normalises parent/child records; it is not a claim that every nested snapshot field is flattened into a separate table.

### B. Notes

Both databases return **every matching ID and note**, not just a count or first page. MongoDB projects `_id` and `consultation.note`; PostgreSQL selects `id, note`. The text index covers **notes only**, excluding the complaint field, so methods search the same input field.

| Search | Expression | 1× matches | 100× matches | Selectivity |
|---|---|---:|---:|---:|
| B1 rare word | **`spirometry`** | 1 | 100 | 0.40% |
| B2 common phrase | **`chest pain`** | 23 | 2,300 | 9.24% |

MongoDB uses quoted `$text` searches with the English text index. The comparator is case-insensitive, unanchored `$regex`, forced to `$natural` collection scan. PostgreSQL uses `ILIKE '%term%'` with the GIN trigram index present, then with that index dropped in a rolled-back transaction. No plan is forced in PostgreSQL. English word/phrase search and substring search are not generally equivalent; the script verifies identical results for these two chosen terms.

### C. Latest lab result per test

Patient: **Deepa d/o Raju**, with **14 historical results across four tests**, at both scales.

- MongoDB: `$match` patient → `$sort` collectedAt descending → `$group` by test with `$first` → return the latest document.
- PostgreSQL: `DISTINCT ON (test)` ordered by test and collected_at descending, returning the same document content.
- Both have a `(patient, test, date DESC)` index. PostgreSQL stores typed search keys and a JSONB result snapshot; it is a benchmark copy, not a new application lab table.

## Timing method

- One persistent connection/client per database; queries run sequentially, without concurrent clients.
- **30 warm-up reads, then 300 timed reads** per operation/method. The table reports the median of those 300 samples. Each 100× run has its own warm-up phase; the same 100× dataset was measured twice.
- `perf_counter_ns` surrounds query submission and complete result fetching. Times include local client round trip and driver decoding, but not connection setup, data loading, index building, result-equality checks or EXPLAIN.
- MongoDB uses batch size 10,000 for note reads, so these result sets fit in one batch. Psycopg automatic prepared statements are disabled. PostgreSQL uses autocommit for reads; temporary index removal uses an explicit rolled-back transaction.
- Tables are `VACUUM ANALYZE`d after loading. No cold-cache runs or artificial index hints are used, except the MongoDB scan comparator.
- Query order is A, B1, B2, C; within each operation MongoDB precedes PostgreSQL. Fixed ordering and uncontrolled host load can affect very small differences.

## Query timings: client round trip included

All values are **median milliseconds**. Separate 100× columns are separate runs, not minimum/maximum samples from one run.

| Operation | Method | 1× | 100× run 1 | 100× run 2 |
|---|---|---:|---:|---:|
| A audit | MongoDB `find_one` | 0.1485 | 0.1384 | 0.1223 |
| A audit | PostgreSQL three tables + `json_agg` | 0.2033 | 0.1581 | 0.1978 |
| B1 rare word | MongoDB text index | 0.2205 | 0.4221 | 0.4357 |
| B1 rare word | MongoDB regex scan | 0.3958 | 15.5837 | 15.6117 |
| B1 rare word | PostgreSQL, trigram index present | 0.4713 | 0.3235 | 0.3244 |
| B1 rare word | PostgreSQL, no trigram index | 0.4133 | 23.9556 | 23.9428 |
| B2 common phrase | MongoDB text index | 0.3328 | 15.8630 | 15.8515 |
| B2 common phrase | MongoDB regex scan | 0.3073 | 15.4405 | 15.4716 |
| B2 common phrase | PostgreSQL, trigram index present | 0.4151 | 3.4160 | 3.4244 |
| B2 common phrase | PostgreSQL, no trigram index | 0.4122 | 23.8621 | 23.8573 |
| C latest labs | MongoDB aggregation | 0.2926 | 0.3091 | 0.3061 |
| C latest labs | PostgreSQL `DISTINCT ON` | 0.1369 | 0.1010 | 0.1116 |

### Plans and documents examined

| Query | Scale | Returned | MongoDB keys examined | MongoDB documents examined |
|---|---|---:|---:|---:|
| Rare word, text | 1× | 1 | 1 | 1 |
| Rare word, regex | 1× | 1 | 0 | 249 |
| Common phrase, text | 1× | 23 | 91 | 68 |
| Common phrase, regex | 1× | 23 | 0 | 249 |
| Rare word, text | 100×, both runs | 100 | 100 | 100 |
| Rare word, regex | 100×, both runs | 100 | 0 | 24,900 |
| Common phrase, text | 100×, both runs | 2,300 | **9,100** | **6,800** |
| Common phrase, regex | 100×, both runs | 2,300 | 0 | 24,900 |
| Latest labs | Both scales, all runs | 4 | 14 | 14 |

The reported **6,800 documents examined** was reproduced exactly for the common phrase. That is an execution-statistics count, not 6,800 matching results; only 2,300 matched.

PostgreSQL chose sequential scans on the 249-note table even with the trigram index present. At 24,900 notes, it chose Bitmap Index Scan → Bitmap Heap Scan with the index, and Seq Scan without it. The latest-lab plan used a bitmap heap scan, a sort and Unique; MongoDB used an indexed patient lookup with sort/group. Do not infer that PostgreSQL skips straight to one entry per test without reading the patient's history.

## Drug autocomplete: formin

This separate test uses **server execution time from EXPLAIN**, not the client-read timings above. Each case has ten warm-up EXPLAINs and **31 measured `EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON)` runs**. The median execution and planning times are reported separately. No sequential-scan disabling or forced bitmap plan is used.

The real query is the SQL from `medsafe/api.py:drugs()` with `q='formin'`: it includes the template-count subquery, prefix/similarity ranking and `LIMIT 12`. The plain comparator is:

```sql
SELECT DrugID, GenericName
FROM Drug
WHERE GenericName ILIKE '%formin%';
```

There are **2,202 drugs** and **13 matching drug names**. The autocomplete returns 12 because of its limit.

| Query | Index | Median execution | Median planning | Drug access path |
|---|---|---:|---:|---|
| Real app autocomplete | `ix_drug_name_trgm` present | **0.093 ms** | 0.068 ms | Bitmap Heap Scan → Bitmap Index Scan |
| Real app autocomplete | Index temporarily dropped | **0.777 ms** | 0.065 ms | Seq Scan |
| Plain SELECT | Index present | **0.022 ms** | 0.051 ms | Bitmap Heap Scan → Bitmap Index Scan |
| Plain SELECT | Index temporarily dropped | **0.703 ms** | 0.043 ms | Seq Scan |

Representative plan structure, chosen from the median-execution run:

```text
Real app, with index (Execution Time 0.093 ms):
Limit (12 rows)
  Result
    Sort (prefix, similarity, name; 13 input rows)
      Bitmap Heap Scan on drug (13 rows, 7 exact heap blocks)
        Bitmap Index Scan on ix_drug_name_trgm
    SubPlan: Aggregate -> Seq Scan on prescriptiontemplate (12 loops)
Shared blocks: 28 hit, 0 read

Real app, without index (Execution Time 0.777 ms):
Limit (12 rows)
  Result
    Sort (prefix, similarity, name; 13 input rows)
      Seq Scan on drug (13 matched, 2189 removed)
    SubPlan: Aggregate -> Seq Scan on prescriptiontemplate (12 loops)
Shared blocks: 28 hit, 0 read

Plain SELECT, with index (Execution Time 0.022 ms):
Bitmap Heap Scan on drug
  Bitmap Index Scan on ix_drug_name_trgm

Plain SELECT, without index (Execution Time 0.703 ms):
Seq Scan on drug
```

The remaining Seq Scan in the indexed app plan reads the tiny **PrescriptionTemplate** table, not Drug. The app query is slower than the plain SELECT because ranking, limiting and template counts are additional work.

### Patient autocomplete

The exact `api.py:patients()` SQL uses `Name ILIKE '%term%' OR NRIC ILIKE 'term%'`, ranked by prefix and name similarity, with limit 10. On the 50-patient setup:

| Search term | Median server execution | Plan |
|---|---:|---|
| `Deepa` | 0.037 ms | Limit → Sort → Seq Scan on Patient |
| `S0` | 0.059 ms | Limit → Sort → Seq Scan on Patient |

The app has a trigram name index but no trigram NRIC index. These observations support the report's qualified statement that the OR query may still scan. They do not prove all patient-search terms or larger datasets must use this plan.

## Report claim versus measured

Labels mean: **confirmed pattern** = claimed count/plan or qualitative observation reproduced; **different number same pattern** = latency or ratio differs but direction holds; **pattern differs** = the reported ordering/generalisation was not reproduced. These labels assess the new run, not the authenticity of unavailable historical measurements.

| Report claim | Measured value(s) | Assessment |
|---|---|---|
| Drug corpus 2,202 rows | 2,202 | confirmed pattern |
| formin sequential scan **1.6 ms** | Real app **0.777 ms**; plain **0.703 ms** | different number same pattern |
| formin bitmap scan **0.24 ms** | Real app **0.093 ms**; plain **0.022 ms** | different number same pattern |
| Seq Scan → bitmap with trigram index | Observed for both drug queries | confirmed pattern |
| 30 warm-ups, median of 300 reads | 30 + 300 for each A/B/C method | confirmed pattern |
| 100× sizes **18,200 / 24,900 / 45,800** | 18,200 audit parents / 24,900 notes / 45,800 labs | confirmed pattern; isolated benchmark copies |
| A MongoDB 1× **0.22 ms** | **0.1485 ms** | different number same pattern; below 1 ms |
| A PostgreSQL 1× **0.27 ms** | **0.2033 ms** | different number same pattern; below 1 ms |
| A MongoDB 100× **0.29–0.62 ms** | **0.1223–0.1384 ms**, faster than PostgreSQL in both runs | pattern differs from reported 100× ordering |
| A PostgreSQL 100× **0.19–0.25 ms** | **0.1581–0.1978 ms**, slower than MongoDB in both runs | pattern differs from reported 100× ordering |
| A “tie”, order flipped between runs | Both under 1 ms, but no ordering reversal | pattern differs; sub-millisecond observation confirmed |
| B1 rare word **100 matches** at 100× | `spirometry`: **1 / 100** | confirmed pattern |
| B1 Mongo text 100× **1.7 ms** | **0.4221 / 0.4357 ms** | different number same pattern |
| B1 Mongo scan 100× **29.4 ms** | **15.5837 / 15.6117 ms** | different number same pattern |
| B1 PG trigram 100× **0.8 ms** | **0.3235 / 0.3244 ms** | different number same pattern |
| B1 PG scan 100× **40.3 ms** | **23.9556 / 23.9428 ms** | different number same pattern |
| B1 index speedups Mongo **17×**, PG **53×** | Mongo **36.9× / 35.8×**; PG **74.1× / 73.8×** | different number same pattern |
| B2 common phrase about **9%** | `chest pain`: **23/249 = 9.24%**, unchanged at 100× | confirmed pattern |
| B2 Mongo text 1× **1.6 ms** | **0.3328 ms** | different number same pattern |
| B2 Mongo scan 1× **1.0 ms** | **0.3073 ms** | different number same pattern |
| B2 PG index present 1× **0.9 ms** | **0.4151 ms**, planner used Seq Scan | different number same pattern; scan cheap at this size |
| B2 PG no index 1× **0.7 ms** | **0.4122 ms** | different number same pattern |
| B2 Mongo text 100× **62.5 ms** | **15.8630 / 15.8515 ms** | different number same pattern; only slightly slower than scan |
| B2 Mongo scan 100× **25.7 ms** | **15.4405 / 15.4716 ms** | different number same pattern |
| B2 PG trigram 100× **6.7 ms** | **3.4160 / 3.4244 ms** | different number same pattern |
| B2 PG scan 100× **42.7 ms** | **23.8621 / 23.8573 ms** | different number same pattern |
| B2 Mongo text examined about **6,800** candidate documents | **6,800 docs**, **9,100 keys**, both 100× runs | confirmed pattern |
| B2 PG trigram about **6×** faster | **6.99× / 6.97×** | different number same pattern |
| C Mongo 1× **0.76 ms** | **0.2926 ms** | different number same pattern |
| C Mongo 100× **0.67–0.85 ms** | **0.3061–0.3091 ms** | different number same pattern |
| C PG 1× **0.13 ms** | **0.1369 ms** | different number same pattern; close absolute value |
| C PG 100× **0.07–0.12 ms** | **0.1010–0.1116 ms**, inside reported range | confirmed pattern |
| C PG **7–9×** faster | **2.14×** at 1×; **3.06× / 2.74×** at 100× | different number same pattern; smaller advantage |
| Latest-lab latency stays roughly flat from 1× to 100× | Mongo **0.293 → 0.306–0.309**; PG **0.137 → 0.101–0.112** | confirmed pattern; per-patient history stays fixed |
| On demo data “every method takes about 1 ms” | Measured medians **0.137–0.471 ms** | pattern differs numerically; all are small |

## Interpretation and limits

1. **Use measured values, not the old timings.** The new run supports most qualitative index observations but not the old absolute numbers, audit ordering reversal or 7–9× lab speedup.
2. **Read the actual plan.** Having an index does not mean the planner uses it. The small note table used sequential scans with the index present; the drug substring query used its trigram index even at 2,202 rows.
3. **Common-word search is not automatically faster with a text index.** Examining 6,800 documents instead of 24,900 did not overcome phrase-verification/index work enough to beat the regex scan here. The 2–3% difference is small and should not be treated as a robust universal ranking.
4. **Round-trip and result-shaping costs matter.** Audit queries return nested JSON; note queries return all matching text; latest labs return four documents. Changing projections, batch sizes, driver preparation or client location can change the result.
5. **The extra SQL tables are experimental.** The app continues to store visits, audits and labs in MongoDB. This benchmark does not claim the Flask app implements dual storage for those features.
6. **Scaled data repeats text and distributions.** New IDs/patients increase total size, but this is not a realistic 100-fold growth in independent clinical content. No write-throughput, cold-cache, durability or concurrent-load result is implied.

## Re-run and evidence

After loading the standard setup scripts and startup SQL into isolated test servers, run from `app/medsafe_app`:

```sh
python tools/bench_sql_vs_nosql.py \
  --pg-dsn "$PG_DSN" --mongo-uri "$MONGO_URI" \
  --confirm-disposable --output /path/outside/git/results.json
```

`PG_DSN` and `MONGO_URI` can also supply defaults directly; `MONGO_DB` selects the source Mongo database. The script requires psycopg 3 and pymongo 4. Its output contains all 300 samples per case, all drug EXPLAIN repetitions, representative operation plans, result counts, server versions/settings and source-data hash. Keep this raw JSON outside version control.

The raw JSON from this run was kept outside version control and is not included in this repository. The source Mongo audit/encounter/lab content hash before and after was:

```text
f1a930776d4aa680d1c4bbdea7eba1bbd749b2fb56d76e10ddaa9daffb7f7c9d
```

Dates are relative to setup time, so a fresh setup changes that hash without changing the intended row counts or note words. The test containers and their data volumes were removed after measurement; the evidence files remain available separately.
