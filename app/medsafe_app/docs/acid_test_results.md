# MedSafe: ACID and query-timing test results

Run on 17 Nov 2026 with `app/medsafe_app/tools/check_db.py`, on Windows, against PostgreSQL 18 and MongoDB (standalone, WiredTiger). Every test either ran in a transaction that was rolled back or used a throwaway table, so the demo data was unchanged.

## Summary

| Property | Database | Result | What was shown |
|---|---|---|---|
| Atomicity | PostgreSQL | **Pass** | A failed statement undid the whole transaction |
| Consistency | PostgreSQL | **Pass** | Trigger, CHECK and foreign key each refused a bad write |
| Consistency | MongoDB | **Pass** | The `$jsonSchema` validator refused an incomplete visit |
| Isolation | PostgreSQL | **Pass** | No dirty read; a second approval waited, then changed 0 rows |
| Durability | PostgreSQL | **Pass** | 1,000 committed rows survived a crash; 500 uncommitted rows did not |
| Durability | MongoDB | **Pass** (script printed FAIL, see note) | 1,000 journaled documents survived a crash |

## A. Atomicity (PostgreSQL)

One transaction: insert a `Diagnosis`, then insert a `Prescription` whose end date is before its start date.

| Step | Result |
|---|---|
| Rows before | Diagnosis 123, Prescription 185 |
| 1. Insert diagnosis | OK. 124 rows seen inside the transaction |
| 2. Insert prescription | `SQLSTATE 23514`: violates check constraint `ck_rx_dates` |
| 3. Next statement | "current transaction is aborted, commands ignored until end of transaction block" |
| Rows after | Diagnosis 123, Prescription 185. Test diagnosis present: 0 |

The diagnosis insert was undone together with the failed prescription.

## B. Consistency

**PostgreSQL**: each attempt was refused and rolled back; prescription 3 stayed `Pending`.

| Rule | Attempt | Error |
|---|---|---|
| Trigger `trg_check_review` | Return a prescription with no note | `23514`: "Returning a prescription to the doctor needs a note." |
| CHECK `ck_review_status` | Set status to `Dispensed` | `23514`: violates check constraint `ck_review_status` |
| Foreign key `diagnosis_nric_fkey` | Diagnosis for NRIC `S0000000X` | `23503`: key is not present in table `patient` |

**MongoDB**: inserting `{_id, nric, visitType}` into `encounters` was refused with `WriteError 121: Document failed validation`. The validator reported the missing fields: `consultation`, `doctor`, `triage`, `visitDate`. Document count stayed at 251.

## C. Isolation (PostgreSQL, read committed)

Two pharmacists approve prescription 3 at the same time. Both run the app's statement:

```sql
UPDATE Prescription SET ReviewStatus = ..., PharmacistID = ..., ReviewedAt = ..., ReviewNotes = ...
WHERE PrescriptionID = 3 AND ReviewStatus = 'Pending'
```

| Moment | Observation |
|---|---|
| Pharmacist 1 updates, transaction left open | rowcount 1 |
| A third connection reads the row | Still `Pending`: no dirty read of the uncommitted approval |
| Pharmacist 2 sends the same update | Waits. `pg_stat_activity`: `wait_event_type = Lock`, blocked by pharmacist 1's connection |
| Pharmacist 1 commits | |
| Pharmacist 2's update returns after 2.03 s | rowcount 0 |
| Final row | `Approved` by pharmacist 1 only |

The row was then put back to `Pending` and checked to be identical to before the test.

## D. Durability (crash test)

Settings checked first:

| PostgreSQL | | MongoDB | |
|---|---|---|---|
| `fsync` | on | Storage engine | WiredTiger (persistent) |
| `synchronous_commit` | on | Journal | on (default) |
| `full_page_writes` | on | Write concern used | `{w: 1, j: true}` |
| `wal_level` | replica | | |

Procedure: commit 1,000 rows in PostgreSQL and leave a second transaction open with 500 uncommitted rows; insert 1,000 documents in MongoDB. Kill both servers with `taskkill /F`, restart the services, and count.

| | Before crash | After restart | Result |
|---|---|---|---|
| PostgreSQL committed rows | 1,000 | 1,000 | Survived |
| PostgreSQL uncommitted rows | 500 (visible only inside their transaction) | 0 | Correctly gone |
| MongoDB documents | 1,000 | 1,000 | Survived |

PostgreSQL restarted at 15:50:31, after the rows were written at 15:50:12. Its log shows crash recovery from the write-ahead log:

```
15:50:31 LOG:  database system was interrupted; last known up at 2026-11-17 15:38:47+08
15:50:35 LOG:  database system was not properly shut down; automatic recovery in progress
15:50:35 LOG:  redo starts at 0/2C16070
15:50:35 LOG:  redo done at 0/2C85198
```

**Note on the MongoDB line.** The script printed `restarted: False` and `FAIL` for MongoDB. That was a bug in the script, not a durability failure: it read MongoDB's UTC clock as Singapore time, so the server's start time looked 8 hours too early. The process ID changed from 8312 to 15980, which shows the server did restart, and all 1,000 documents were present. The script has since been fixed.

## E. Limits: what the system does not guarantee

1. **No single transaction across the two databases.** Saving a consultation holds the PostgreSQL transaction open, writes the visit to MongoDB, and commits PostgreSQL only if MongoDB accepted it. The audit record is written afterwards through an outbox that retries if MongoDB is down. That is eventual consistency for the audit record, not atomicity.
2. **MongoDB runs standalone.** The test confirmed multi-document transactions are refused ("only allowed on a replica set member or mongos"). Each single-document write is atomic.
3. **Simultaneous prescribing (write skew).** The safety check reads the patient's approved, active medicines before the prescribing transaction starts. Two doctors prescribing interacting drugs for the same patient at the same moment could both pass. The pharmacist's review is the later check.

## Query timing, with and without indexes

Table sizes: drug 2,202; contains 2,697; active ingredients 2,008; interactions 6,684; patients 50; diagnoses 123; prescriptions 185.

**PostgreSQL** (`EXPLAIN (ANALYZE, BUFFERS)`; "without" drops the indexes inside a transaction that is rolled back)

| Query | Patient + drug | With indexes | Without indexes |
|---|---|---|---|
| Active medications | Deepa d/o Raju + ibuprofen | 0.401 ms, 489 rows read | 0.472 ms, 2,808 rows |
| | Lau Ah Seng + ibuprofen | 0.483 ms, 457 rows | 0.774 ms, 2,685 rows |
| | Jonathan Tan Jia Le + carbamazepine | 0.323 ms, 381 rows | 0.321 ms, 311 rows |
| Drug-interaction check | Deepa d/o Raju + ibuprofen | 0.627 ms, 496 rows | 2.690 ms, 21,599 rows |
| | Lau Ah Seng + ibuprofen | 0.414 ms, 461 rows | 2.597 ms, 18,779 rows |
| | Jonathan Tan Jia Le + carbamazepine | 0.193 ms, 382 rows | 0.249 ms, 315 rows |
| Allergy check | Deepa d/o Raju + ibuprofen | 0.060 ms, 2 rows | 0.028 ms, 10 rows |
| | Lau Ah Seng + ibuprofen | 0.034 ms, 2 rows | 0.039 ms, 10 rows |
| | Jonathan Tan Jia Le + carbamazepine | 0.032 ms, 3 rows | 0.415 ms, 4,714 rows |

**MongoDB** (`explain('executionStats')`; "without" forces a collection scan)

| Query | With index | Without index |
|---|---|---|
| `patient_history` by NRIC (3 patients) | IXSCAN `ix_hist_patient_type`: 2–9 documents examined, 0.35–0.46 ms | COLLSCAN: 202 documents examined, 0.30–0.42 ms |
| `encounters` note search "wheeze", all patients | Text index `tx_enc_notes`: 3 documents examined, 0.43 ms | COLLSCAN: 251 documents examined, 1.08 ms |
| Same search, one patient | 6 documents examined, 0.41 ms | 251 documents examined, 1.01 ms |

**What the numbers show**

- The interaction check gains the most: about 4 to 6 times faster for patients on several medicines, reading roughly 500 rows instead of about 20,000. It runs on the largest table (6,684 interaction rows).
- On small tables the indexes make little or no difference, and are sometimes slightly slower (active medications for one patient; one allergy check). With 50 patients and 185 prescriptions, a full scan is already cheap.
- In MongoDB the index cuts documents examined from 202 to under 10, but the time is the same at this size. The text index is about 2.5 times faster than scanning 251 notes.
- Overall: indexes pay off as tables grow. On the 6,684-row interaction table the gain is already clear; on the 50-patient tables it is not.
