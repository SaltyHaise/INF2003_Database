# MedSafe: transaction considerations

How MedSafe keeps its data correct when one action writes to both PostgreSQL and MongoDB, what is guaranteed, and where the guarantees stop. This file is meant to stand on its own: it can be read, or pasted into a chat, without the rest of the repo.

## Context

- **MedSafe** is a university database project (INF2003, group G61): a Flask app in which doctors record a patient visit and prescribe, and pharmacists review prescriptions before dispensing.
- **PostgreSQL 18** holds the structured clinical data: patients, doctors, pharmacists, logins, diagnoses, prescriptions, dose templates, drugs, ingredients, interactions and allergies.
- **MongoDB** (one standalone server, *not* a replica set) holds visits (`encounters`), medical history (`patient_history`), lab results and lab rules, and the prescription audit trail (`prescription_audit`).
- The app talks to both with **psycopg 3** and **pymongo**. There is no transaction coordinator between them.
- PostgreSQL runs at the default isolation level, **read committed**.

Tests referred to below were run with `app/medsafe_app/tools/check_db.py`; the results are in `docs/acid_test_results.md`.

## The main flow: saving a consultation

One click of **Save** on the Consult page (`medsafe/consult.py`, `save()`, line 141) does this, in order:

| Step | What happens | Where | If it fails |
|---|---|---|---|
| 1. Validate | Every field is checked in Python, and the drug-safety check runs again on the server (the page is never trusted) | lines 150–206 | The page is shown again with the errors and what was typed. **Nothing is written** |
| 2. PostgreSQL writes | Inside one transaction, not yet committed: a new diagnosis if needed, any custom dose template, and one `Prescription` row per medicine (up to 6) | lines 210–224 | PostgreSQL refuses (CHECK, foreign key or trigger) → `rollback()`, the error is shown. **Nothing is written** |
| 3. MongoDB visit | The visit document is inserted into `encounters`, listing the new prescription IDs. A `$jsonSchema` validator checks it | line 261 | Validator refuses, or MongoDB unreachable → PostgreSQL `rollback()`. **Nothing is written** |
| 4. PostgreSQL commit | The transaction from step 2 commits | line 269 | Commit fails → the visit from step 3 is deleted (line 271) so both databases agree, then the error is raised |
| 5. MongoDB audits | One `prescription_audit` document per prescription: the alerts the doctor saw, the doctor's reason, the advice | line 285, via `medsafe/outbox.py` | If MongoDB errors, the write is appended to `instance/mongo_outbox.jsonl` and retried at the start of later requests |

The pharmacist's review (`medsafe/pharmacist.py`, line 79) is simpler: one conditional `UPDATE … WHERE PrescriptionID = ? AND ReviewStatus = 'Pending'` in PostgreSQL. If `rowcount` isn't 1, it rolls back ("already reviewed"). Then it appends the decision to the MongoDB audit through the outbox.

The design idea: **PostgreSQL is the source of truth for prescriptions and their status.** MongoDB holds the visit and the audit trail. For the visit, the app keeps the PostgreSQL transaction open until MongoDB has accepted the visit, and undoes the visit if the commit fails. This is a small **saga**: each step has a compensating undo step.

## What is guaranteed (and was tested)

| Property | Guarantee | Evidence |
|---|---|---|
| Atomicity (PostgreSQL) | A consultation's diagnosis and all its prescriptions are saved together or not at all | Test A: a diagnosis insert followed by a prescription that breaks `ck_rx_dates`. The whole transaction failed, and the diagnosis count was unchanged |
| Consistency (PostgreSQL) | CHECK constraints (`ck_rx_dates`, `ck_review_status`), foreign keys and the trigger `trg_check_review` refuse bad writes | Test B: each rule refused a bad write inside a rolled-back transaction |
| Consistency (MongoDB) | `$jsonSchema` validators refuse incomplete or malformed documents | Test B: an `encounters` document missing required fields was refused ("Document failed validation", code 121) |
| Isolation (PostgreSQL) | No dirty reads; two pharmacists can't both approve one prescription | Test C: the second `UPDATE` waited on the first's row lock, then updated 0 rows |
| Durability (PostgreSQL) | Committed rows survive a hard crash; uncommitted rows are discarded | Test D: after `taskkill /F`, 1000 committed rows survived and 500 uncommitted rows were gone. `fsync`, `synchronous_commit` and `full_page_writes` are all `on` |
| Durability (MongoDB) | Writes made with `j: true` survive a hard crash | Test D: 1000 documents inserted with `j: true` survived |
| Atomicity (MongoDB) | Each single-document write is all-or-nothing | Built into MongoDB |

## Where the guarantees stop

These come from reading the code. They have **not** been reproduced by a test yet.

| # | Failure | Result | Why |
|---|---|---|---|
| 1 | The app process dies between step 3 and step 4 | **An orphan visit:** the MongoDB visit exists, but PostgreSQL rolled back its prescriptions, so it lists prescription IDs that don't exist | The compensating delete (line 271) only runs if the Python process is still alive |
| 2 | The commit in step 4 fails *ambiguously* (the connection drops after PostgreSQL actually committed) | The visit is deleted although the prescriptions exist | The app can't tell "commit failed" from "commit succeeded but the reply was lost" |
| 3 | The app process dies between step 4 and step 5 | **Prescriptions with no audit document.** The pharmacist then sees the prescription *without the doctor's alerts and reason* | The outbox only catches MongoDB errors while the app runs. A crash loses writes that were never queued. The outbox file is also not flushed to disk explicitly |
| 4 | MongoDB crashes just after accepting a write | That write may be lost | The app's `MongoClient` (`medsafe/db.py`, line 53) uses the default write concern, which doesn't wait for the journal. Only the durability test used `j: true` |
| 5 | The doctor double-clicks Save | Probably two visits and duplicate prescriptions | Nothing disables the button after a click or detects a repeated form. The safety check compares only against *approved* medicines, so a pending duplicate isn't flagged |
| 6 | Two doctors prescribe interacting drugs for the same patient at the same moment | Both can pass the safety check (**write skew**) | The check reads before the transaction, under read committed, and only sees approved medicines. Neither doctor sees the other's pending prescription. The pharmacist's review is the only later check |
| 7 | Any multi-document change in MongoDB | Not atomic | A standalone MongoDB server refuses multi-document transactions ("Transaction numbers are only allowed on a replica set member or mongos", code 20, seen in test E) |

## Is this a SQL vs NoSQL difference?

Only partly.

- **Yes:** PostgreSQL gives multi-row ACID transactions by default, and the app relies on that to make a consultation all-or-nothing.
- **Partly:** our MongoDB can't group documents into one transaction because it runs **standalone**. MongoDB supports multi-document ACID transactions on a replica set (since version 4.0), so the accurate statement is "our standalone MongoDB", not "MongoDB can't".
- **No:** gaps 1–3 come from writing **to two separate databases**. No single transaction spans both, and the same gaps would exist with two PostgreSQL databases. The standard answers are a saga (compensating steps, which the app partly does), a **transactional outbox**, or two-phase commit (heavy, and MongoDB doesn't take part in it).
- **No:** gaps 3–5 are app design and configuration choices, and can be fixed.

**Suggested wording for the report:**

> Within each database, ACID holds: PostgreSQL makes the whole consultation one transaction, and MongoDB makes each document write atomic and validated. Across the two there is no shared transaction, so the app uses compensating steps: it rolls back PostgreSQL if MongoDB refuses the visit, and deletes the visit if the PostgreSQL commit fails. Audit records are eventually consistent through a retry outbox. This handles ordinary failures, but a crash at the exact moment between the two writes can leave them disagreeing. That is a known limit of using two databases, not a fault of either one.

## Possible fixes

Roughly in order of value. None of these is implemented yet.

1. **Transactional outbox for audits (fixes gap 3).** Insert each audit as a row in a PostgreSQL `outbox` table inside the step-2 transaction, then copy rows to MongoDB and mark them sent. An audit then exists exactly when its prescription exists, and nothing is lost on a crash.
2. **Visit after commit, or a status on the visit (fixes gaps 1–2).** Either insert the visit with `status: "pending"` and set it to `"saved"` after the PostgreSQL commit, ignoring pending visits older than a few minutes; or move the visit itself into the outbox. A small clean-up job can also remove visits whose prescription IDs don't exist.
3. **`j: true` on app writes (fixes gap 4).** Set `w=1, journal=True` on the `MongoClient`, so MongoDB confirms a write only once it's in the journal on disk. Each write takes slightly longer.
4. **Prevent double submits (fixes gap 5).** Disable Save after the first click, and add a one-time form token that the server accepts only once.
5. **Close the write skew (gap 6).** Lock the patient row with `SELECT … FROM Patient WHERE NRIC = ? FOR UPDATE` at the start of step 2, and rerun the interaction check *inside* the transaction, including pending prescriptions. Alternatively, run the transaction at `SERIALIZABLE` and retry on serialization failures.

## Questions worth thinking through

- Which gaps matter for *patient safety*, and which are only bookkeeping? (Gap 3 hides alerts from the pharmacist; gap 1 leaves a stray visit record.)
- Would a MongoDB replica set remove any of these gaps? (It removes gap 7, not gaps 1–3.)
- Why does the app commit PostgreSQL *after* the MongoDB visit, rather than before?
- What would two-phase commit cost here, and why don't most web apps use it?
