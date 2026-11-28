# Alternative indexes for medsafety

Index set for the `medsafety` schema (`setup/medsafety_full_setup_postgres.sql`).
Two files, applied in order:

| File | Needs | Contents |
|------|-------|----------|
| `create_indexes.sql` | nothing extra | B-tree, partial and GiST indexes |
| `trigram_indexes.sql` | `pg_trgm` contrib package | GIN trigram and full-text indexes for name search |

## Apply

Use a disposable database. Do not run these against the populated `medsafety` database without approval.

```sh
createdb -U postgres medsafety_idx_test
psql -U postgres -d medsafety_idx_test -v ON_ERROR_STOP=1 -f setup/medsafety_full_setup_postgres.sql
psql -U postgres -d medsafety_idx_test -v ON_ERROR_STOP=1 -f alt_indexes/create_indexes.sql
psql -U postgres -d medsafety_idx_test -v ON_ERROR_STOP=1 -f alt_indexes/trigram_indexes.sql   # after installing pg_trgm
```

Both files use `IF NOT EXISTS`, so re-running them is safe.

## Indexes, how they work, and what they gain

Speedups are mean query latency without vs. with the index on the scaled test data described under [Performance](#performance).

| Index | Type | How it works | Measured gain |
|-------|------|--------------|---------------|
| `ix_diagnosis_nric` | B-tree on `Diagnosis(NRIC)` | Jumps straight to one patient's diagnoses instead of scanning every row. First hop of every safety check. | 79.5 ms → 0.025 ms (~3,200×) |
| `ix_prescription_approved_cover` | Partial B-tree on `Prescription(DiagnosisID)` where `ReviewStatus = 'Approved'`, `INCLUDE`s template ID, start and end | Indexes only approved rows, so it stays small. The included columns let a query that selects only those columns skip the table (index-only scan). | Active medications for a patient: 163 ms → 0.094 ms (~1,700×) |
| `ix_prescription_pending` | Partial B-tree on `Prescription(DiagnosisID)` where `ReviewStatus = 'Pending'` | Only ~7% of rows are pending, so the index is tiny. Serves both "pending for this diagnosis" and the whole review queue. | One diagnosis: 56.6 ms → 0.017 ms (~3,300×). Whole queue count: 57.8 ms → 3.9 ms (~15×) |
| `ix_isallergicto_ingredient` | B-tree on `IsAllergicTo(IngredientID)` | "Who is allergic to X". The primary key `(NRIC, IngredientID)` already covers lookup by patient. | 3.5 ms → 0.048 ms (~74×) |
| `ix_prescription_active_range` | GiST on `daterange(PrescriptionStart, PrescriptionEnd, '[]')` | Stores each prescription as a date range, so "active on date D" is one overlap lookup. A NULL end becomes an open-ended range. Query with the same expression: `WHERE daterange(PrescriptionStart, PrescriptionEnd, '[]') @> CURRENT_DATE`. | 181 ms → 37 ms (~5×) for a date matching ~20% of the table |
| `ix_diagnosis_doctorid` | B-tree | Reverse lookup by doctor, and FK delete checks. | Count by doctor: 21.3 ms → 2.9 ms (~7×) |
| `ix_has_side_effect_se` | B-tree | Reverse lookup by side effect, and FK delete checks. | 0.029 ms → 0.014 ms (~2×) |
| `ix_diagnosis_diseaseid` | B-tree | Reverse lookup by disease, and FK delete checks. | None measured. Only 26 distinct values, so the planner rarely uses it. |
| `ix_prescriptiontemplate_drugid` | B-tree | Template to drug joins. | None measured. The table has 38 rows, so the planner scans it. |
| `ix_drug_interaction_example_fts` | GIN on `to_tsvector('english', example_sentence)` | Maps each word to the rows that contain it, so a text search reads a few index pages instead of every sentence. Query with `to_tsvector('english', example_sentence) @@ plainto_tsquery('english', '...')`. | 2,231 ms → 0.060 ms (~37,000×) |
| `ix_drug_name_trgm`, `ix_active_ingredient_name_trgm`, `ix_ingredient_indication_trgm` | GIN with `pg_trgm` | Splits text into 3-letter chunks and indexes them, so `ILIKE '%term%'` and `similarity()` can use an index. | **Not measured.** `pg_trgm` isn't installed on the test server. |

## Performance

Measured on PostgreSQL 18.6 in a private disposable cluster. The `medsafety` database was not touched.

- **Method:** `pgbench`, 1 client, 6 s per query, warm cache, `VACUUM ANALYZE` before each run. The same query ran with no alt indexes, then again after `create_indexes.sql` and the full-text index.
- **Scaled data:** 200k patients, 1M diagnoses, 2M prescriptions (92% Approved, 7% Pending, 1% Rejected), 200k allergies, 140k interaction rows. Random synthetic values, so use the numbers as relative, not absolute.
- **Shipped data (120 diagnoses, 182 prescriptions):** the indexes make no useful difference. Tables fit in a few pages, so a sequential scan costs 10–60 µs. Most queries ran 8–16% slower, probably extra planning work. The exception is full-text search (107 ms → 0.041 ms), because `drug_interaction` already has 6.7k rows of long text.

### Costs at scale

- **Size:** the indexes add about 149 MB on top of 200 MB of table data. The prescription range index (62 MB) and covering index (57 MB) are the largest.
- **Build time:** about 2.2 s for the full-text index, 30–300 ms for the others.
- **Writes:** inserting 100k diagnoses took about 1.0 s with the indexes vs. 0.77 s without (+30%). Inserting 200k prescriptions took about 2.5–2.7 s vs. 1.5 s (+60–75%). Every index is another structure to update on each write. This schema is read-heavy, so the trade is usually worth it.

### Limits

- "Active on date" still takes 37 ms in the test, because it matches about 20% of the table. The index can't make a large result small.
- Combining the date range with a patient filter (`diagnosisid = …`) uses the GiST index, then filters its roughly 350k matches. That combination needs its own index.
- `trigram_indexes.sql` also holds the full-text index. Without `pg_trgm`, `ON_ERROR_STOP=1` aborts at `CREATE EXTENSION` and that index isn't created. I created it separately for the test.
- Single-client, cached runs show per-query latency, not concurrent throughput.

## Not included

- **No exclusion constraint for overlapping prescriptions.** NRIC is on `Diagnosis` and DrugID is on `PrescriptionTemplate`, so one table can't enforce "no overlapping prescriptions of the same drug for one patient". This needs a denormalized column or a trigger.
- **Other unindexed foreign keys.** `Prescription.PrescriptionTemplateID` and `Prescription.PharmacistID` have no index.


## SQL Queries Tested 
| SQL Query | Alt Indexes | Normal Indexes |
|-----------|-------------|----------------| 
| EXPLAIN (ANALYZE, BUFFERS)<br> SELECT * FROM drug<br> WHERE drug_id = 100;  |  Index Scan using drug_pkey on drug  (cost=0.29..8.30 rows=1 width=81) (actual time=0.006..0.006 rows=1.00 loops=1)<br>   Index Cond: (drug_id = 100)<br>   Index Searches: 1<br>   Buffers: shared hit=3<br> Planning:<br>   Buffers: shared hit=149 dirtied=2<br> Planning Time: 0.232 ms<br> Execution Time: 0.025 ms<br>(8 rows) |  Index Scan using drug_pkey on drug  (cost=0.29..8.30 rows=1 width=81) (actual time=0.222..0.223 rows=1.00 loops=1)<br>   Index Cond: (drug_id = 100)<br>   Index Searches: 1<br>   Buffers: shared read=3<br> Planning:<br>   Buffers: shared hit=125 read=4<br> Planning Time: 1.095 ms<br> Execution Time: 0.254 ms<br>(8 rows)<br>
| EXPLAIN (ANALYZE, BUFFERS)<br>SELECT *<br>FROM drug; |  Seq Scan on drug  (cost=0.00..243.94 rows=9994 width=81) (actual time=0.008..0.270 rows=9994.00 loops=1)<br>   Buffers: shared hit=144<br> Planning Time: 0.026 ms<br> Execution Time: 0.438 ms<br>(4 rows) |  Seq Scan on drug  (cost=0.00..243.94 rows=9994 width=81) (actual time=0.396..1.785 rows=9994.00 loops=1)<br>   Buffers: shared hit=1 read=143<br> Planning Time: 0.027 ms<br> Execution Time: 1.961 ms<br>(4 rows)<br>
| EXPLAIN (ANALYZE, BUFFERS)<br>SELECT d.drug_id, i.ingredient_id<br>FROM drug d<br>JOIN drug_ingredient di<br>    ON d.drug_id = di.drug_id<br>JOIN active_ingredient i<br>    ON di.ingredient_id = i.ingredient_id<br>WHERE d.drug_id = 100; | Nested Loop  (cost=0.85..12.91 rows=1 width=8) (actual time=0.019..0.020 rows=1.00 loops=1)<br>   Buffers: shared hit=9<br>   ->  Nested Loop  (cost=0.57..8.62 rows=1 width=8) (actual time=0.013..0.014 rows=1.00 loops=1)<br>         Buffers: shared hit=6<br>         ->  Index Only Scan using drug_ingredient_pkey on drug_ingredient di  (cost=0.29..4.30 rows=1 width=8) (actual time=0.006..0.006 rows=1.00 loops=1)<br>               Index Cond: (drug_id = 100)<br>               Heap Fetches: 0<br>               Index Searches: 1<br>               Buffers: shared hit=3<br>         ->  Index Only Scan using drug_pkey on drug d  (cost=0.29..4.30 rows=1 width=4) (actual time=0.006..0.006 rows=1.00 loops=1)<br>               Index Cond: (drug_id = 100)<br>               Heap Fetches: 0<br>               Index Searches: 1<br>               Buffers: shared hit=3<br>   ->  Index Only Scan using active_ingredient_pkey on active_ingredient i  (cost=0.28..4.29 rows=1 width=4) (actual time=0.005..0.005 rows=1.00 loops=1)<br>         Index Cond: (ingredient_id = di.ingredient_id)<br>         Heap Fetches: 0<br>         Index Searches: 1<br>         Buffers: shared hit=3<br> Planning:<br>   Buffers: shared hit=204 dirtied=5<br> Planning Time: 0.315 ms<br> Execution Time: 0.037 ms<br>(23 rows)<br> |  Nested Loop  (cost=0.85..12.91 rows=1 width=8) (actual time=0.155..0.156 rows=1.00 loops=1)<br>   Buffers: shared hit=5 read=4<br>   ->  Nested Loop  (cost=0.57..8.62 rows=1 width=8) (actual time=0.147..0.147 rows=1.00 loops=1)<br>         Buffers: shared hit=3 read=3<br>         ->  Index Only Scan using drug_ingredient_pkey on drug_ingredient di  (cost=0.29..4.30 rows=1 width=8) (actual time=0.043..0.043 rows=1.00 loops=1)<br>               Index Cond: (drug_id = 100)<br>               Heap Fetches: 0<br>               Index Searches: 1<br>               Buffers: shared hit=1 read=2<br>         ->  Index Only Scan using drug_pkey on drug d  (cost=0.29..4.30 rows=1 width=4) (actual time=0.102..0.103 rows=1.00 loops=1)<br>               Index Cond: (drug_id = 100)<br>               Heap Fetches: 0<br>               Index Searches: 1<br>               Buffers: shared hit=2 read=1<br>   ->  Index Only Scan using active_ingredient_pkey on active_ingredient i  (cost=0.28..4.29 rows=1 width=4) (actual time=0.008..0.008 rows=1.00 loops=1)<br>         Index Cond: (ingredient_id = di.ingredient_id)<br>         Heap Fetches: 0<br>         Index Searches: 1<br>         Buffers: shared hit=2 read=1<br> Planning:<br>   Buffers: shared hit=179 read=12 dirtied=2<br> Planning Time: 1.559 ms<br> Execution Time: 0.172 ms<br>(23 rows)


