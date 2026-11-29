# MedSafe (INF2003 G61)

MedSafe is a Flask web app that checks a prescription for safety problems before the pharmacy dispenses it. Doctors record a visit and prescribe; pharmacists review and approve. It uses **PostgreSQL** and **MongoDB** together.

## Where to find things

| You want to… | Open |
|---|---|
| Install everything and run the app for the first time | [`medsafety_setup/INSTALLATION_GUIDE.md`](medsafety_setup/INSTALLATION_GUIDE.md) |
| Know what the database setup scripts contain, or run their checks | [`medsafety_setup/README.md`](medsafety_setup/README.md) |
| See how the raw public datasets were cleaned | [`medsafety_setup/data_pipeline/README.md`](medsafety_setup/data_pipeline/README.md) |
| See every screen with screenshots, in the order you'd use them | [`app/medsafe_app/docs/walkthrough/index.html`](app/medsafe_app/docs/walkthrough/index.html) (open it in a browser) |
| See the presentation slides | [`app/medsafe_app/docs/presentation/MedSafe_G61_Presentation.pptx`](app/medsafe_app/docs/presentation/MedSafe_G61_Presentation.pptx) |
| See the ER diagram | [`app/medsafe_app/docs/er/medsafe_er.png`](app/medsafe_app/docs/er/medsafe_er.png); the source [`medsafe_er.dbml`](app/medsafe_app/docs/er/medsafe_er.dbml) opens in dbdiagram.io |
| Read the ACID test results and query timings | [`app/medsafe_app/docs/acid_test_results.md`](app/medsafe_app/docs/acid_test_results.md) |
| Read the SQL vs MongoDB benchmark and drug-search index test behind report sections 3.1 and 3.3 | [`app/medsafe_app/docs/sql_vs_nosql_benchmark.md`](app/medsafe_app/docs/sql_vs_nosql_benchmark.md); re-run with [`app/medsafe_app/tools/bench_sql_vs_nosql.py`](app/medsafe_app/tools/bench_sql_vs_nosql.py) |
| Understand what happens when a save writes to both databases, and where the guarantees stop | [`app/medsafe_app/docs/transaction_considerations.md`](app/medsafe_app/docs/transaction_considerations.md) |
| Re-run those tests yourself | [`app/medsafe_app/tools/check_db.py`](app/medsafe_app/tools/check_db.py) (instructions at the top of the file) |
| Read about extra indexes tested on a large copy of the data | [`app/medsafe_app/docs/indexes_findings.md`](app/medsafe_app/docs/indexes_findings.md); the SQL is in [`app/medsafe_app/indexes/alt_indexes/`](app/medsafe_app/indexes/alt_indexes/) |
| Read about the experimental learned index (`pgm_date`) | [`app/medsafe_app/indexes/pgm_date/README.md`](app/medsafe_app/indexes/pgm_date/README.md) |
| See the views, trigger, indexes and login table the app creates | [`app/medsafe_app/sql/app_objects_postgres.sql`](app/medsafe_app/sql/app_objects_postgres.sql) |

## Run it

The full steps, with fixes for common problems, are in the [setup guide](medsafety_setup/INSTALLATION_GUIDE.md). In short:

1. Set up both databases with the scripts in `medsafety_setup`, **on the same day**. The demo dates are relative to the day you run them, so re-run both before every demo.
2. In a terminal inside `app/medsafe_app`:

   ```
   python -m venv .venv
   .venv\Scripts\activate            (Mac: source .venv/bin/activate)
   python -m pip install -r requirements.txt
   copy .env.example .env            (Mac: cp .env.example .env)
   ```

3. Open `.env` and put your PostgreSQL password into `PG_DSN`.
4. Run `python run.py` and open **http://127.0.0.1:5000**.

### Sign in

On its first start the app creates one login per doctor and pharmacist. Every demo login uses the password **`medsafe123`**.

| Role | Usernames | Example |
|---|---|---|
| Doctor | `doctor1` to `doctor8` | `doctor3` is Dr Ganesh Iyer |
| Pharmacist | `pharmacist1` to `pharmacist5` | `pharmacist1` is Chong Wai Kit |

> Every time it starts, the app runs `app/medsafe_app/sql/app_objects_postgres.sql` to create its views, trigger, indexes and login table. Re-running the database setup removes them; the next start puts them back.

## Try the demo

Re-run both setup scripts first, or some alerts won't appear (the demo medicines expire as the days pass).

| Sign in as | Inputs to give | Expected result |
|---|---|---|
| `doctor3` | **Consult** → patient *Deepa d/o Raju* → reason "knee pain" → diagnosis *Osteoarthritis of knee* | The medicines for knee arthritis appear, each checked. Ibuprofen and naproxen warn about her warfarin, high INR, low kidney function and past stomach ulcer |
| `doctor3` | Tick ibuprofen and save without giving a reason | Refused, and what you typed is kept. Add a reason, save, and the prescription goes to the pharmacy |
| `doctor3` | *Foo Ai Ling* → *Heart failure* → tick lisinopril → under Advice, click **Add how to take it…** | Warns about her spironolactone and her high potassium result; the advice box fills in the dose and side effects |
| `doctor3` | Tick two or three medicines in one visit | Each gets its own dose card, and the medicines are also checked against each other. One save stores them all, or none |
| `pharmacist1` | **Review queue** | Pending prescriptions, most serious alerts first, with the alerts the doctor saw and the doctor's reason |
| `pharmacist1` | Approve *Jonathan Tan Jia Le*'s carbamazepine without a note | Refused by the database (a PostgreSQL trigger): he has a severe allergy to it |
| Either | **Drug reference** → warfarin, then **Insights** | Products, interactions and side effects; charts drawn from both databases |
| Anyone | A wrong password, or a pharmacist opening a doctor's page | "Wrong username or password", or sent back to their own home page |

## Screens

| Screen | Who uses it | What it's for |
|---|---|---|
| Sign in | Everyone | Username and password; doctors land on Consult, pharmacists on the Review queue |
| Consult | Doctor | Record a visit and prescribe, in five steps: reason for visit, examination (optional), diagnosis, medicines, advice. The patient's allergies, medicines, conditions and labs stay in view beside it. Each medicine is checked for safety before it can be sent |
| Patient records | Doctor (can edit), pharmacist (view only) | Find a patient by name or by first letter (A–Z), then see everything about them: details, allergies, prescriptions, diagnoses, history, past visits and lab results |
| Review queue | Pharmacist | Check pending prescriptions, approve and dispense, or return one to the doctor with a note |
| Dispensed | Pharmacist | Recently approved and returned prescriptions |
| Drug reference | Both | Browse drugs A–Z, or search for a drug or ingredient to see its products, interactions and side effects |
| Insights | Both | Patients taking medicines that interact, patients on many medicines, most prescribed drugs, and how pharmacists handled prescriptions sent despite alerts |

## Which database stores what

| Data | Database | Why |
|---|---|---|
| Patients, doctors, pharmacists, logins, diseases, diagnoses, prescriptions, dose templates | PostgreSQL | Fixed structure and foreign keys; a prescription's status must never be inconsistent |
| Drugs, ingredients, interactions, allergies, side effects | PostgreSQL | Needs joins, and the interaction lookup on ingredient pairs |
| Visits: triage, history, examination, plan (`encounters`) | MongoDB | Each visit examines different body systems, so the shape varies; notes are searchable by text |
| Medical history (`patient_history`) | MongoDB | Each kind of event (condition, procedure, lifestyle, family) has a different shape |
| Lab results (`lab_results`) and lab rules (`lab_rules`) | MongoDB | A time series per patient; rules are matched to results in one aggregation |
| Prescription audit trail (`prescription_audit`) | MongoDB | One document per prescription, holding its alerts and every decision made on it |

## The safety check (`app/medsafe_app/medsafe/safety.py`)

Each medicine the doctor considers is compared with the patient's **active** medicines (approved, and today falls within the prescription dates):

| Alert | What it catches | Where the data comes from |
|---|---|---|
| Interaction | The new medicine reacts with one the patient already takes | PostgreSQL `DrugtoDrugInteraction` |
| Allergy | The patient is allergic to an ingredient | PostgreSQL `IsAllergicTo` |
| Duplicate | The patient already takes the same ingredient | PostgreSQL |
| Same visit | Two medicines ticked in this visit interact, or share an ingredient | PostgreSQL |
| Lab | A recent lab result makes the medicine risky (e.g. high potassium) | MongoDB `lab_rules` and `lab_results` |
| History | A past condition makes the medicine risky (e.g. stomach ulcer with an NSAID) | MongoDB `patient_history`, and PostgreSQL diagnoses |

The check runs again on the server when the doctor saves, so the page can't be bypassed. The alerts are stored with the prescription, so the pharmacist sees exactly what the doctor saw.

## Writing to two databases

- **Saving a consultation:** the diagnosis and every prescription are written in **one PostgreSQL transaction**. That transaction is held open while the visit is saved to MongoDB, and committed only if MongoDB accepts the visit. If anything fails, nothing is saved.
- **Audit records and review decisions:** written to PostgreSQL first, then MongoDB. If the MongoDB write fails, it is saved in `instance/mongo_outbox.jsonl` and retried on the next request (`medsafe/outbox.py`).
- **PostgreSQL is the source of truth** for prescription status. The two databases never share a single transaction, which is a useful point for the SQL vs NoSQL comparison in the report.

## Database features used

### PostgreSQL

In `app/medsafe_app/sql/app_objects_postgres.sql` and the queries in `app/medsafe_app/medsafe/`.

- **Views:** saved queries the screens reuse.
  - `v_prescription_detail`: a prescription joined with its patient, prescriber, drug and dose.
  - `v_active_medications`: only the medicines a patient is taking today.
  - `v_pending_reviews`: the pharmacist's queue.
- **Trigger `trg_check_review`:** refuses a review that breaks the rules. A review must name the pharmacist and time, returning a prescription needs a note, and approving a drug the patient is severely allergic to needs a note.
- **CHECK constraints:** a prescription can't end before it starts; the status must be Pending, Approved or Rejected; a login belongs to exactly one doctor *or* one pharmacist.
- **Foreign keys:** every diagnosis and prescription points at real rows. A diagnosis that still has prescriptions can't be removed; the app shows a clear message instead.
- **`AppUser` login table:** stores usernames with salted password hashes (scrypt), never the passwords themselves. It links to `Doctor` or `Pharmacist` instead of copying their names, so the table stays in BCNF.
- **`Prescription.PrescriberID`:** records the doctor who wrote each prescription, which can differ from the doctor who made the diagnosis.
- **Trigram indexes (`pg_trgm`, GIN):** make search-as-you-type fast when the text appears anywhere in a name, with the closest matches ranked first using `similarity()`.
- **Partial indexes:** index only approved or only pending prescriptions, so they stay small and match what the safety check and the queue actually read.
- **Expression index `ix_patient_name_letter`:** a B-tree on the first letter of a patient's name, used by the A–Z list in Patient records.
- **Optimistic concurrency:** a review only updates a prescription that is still Pending, so two pharmacists can't both decide the same one.
- **Queries:** CTEs (`WITH`), `LEAST`/`GREATEST` to look up an ingredient pair stored in either order, `array_agg`, `bool_or`, `string_agg`, the window function `rank()`, `HAVING` with a subquery, and `ON CONFLICT … DO UPDATE` (adding the same allergy again updates it).

### MongoDB

- **`$jsonSchema` validation:** every collection rejects documents with missing or wrong fields. `patient_history` has a different schema for each event type.
- **Partial unique index:** a patient can have only one *current* smoking status and one *current* alcohol status.
- **Text index:** searches visit notes and complaints by word.
- **Aggregation pipelines:** used for lab alerts, the latest result per test, and analytics (`$lookup`, `$unwind`, `$group`, `$filter`, `$dateSubtract`, `$cond`).
- **Embedded arrays:** a prescription's `alerts` and `events` live inside its audit document, updated with `$push` and `$addToSet`.
- **Soft delete:** a wrong history entry is marked `entered_in_error`, not deleted, so the record of what happened is kept.

### App

- **Sign-in:** username and password, checked against salted hashes. A wrong username takes as long to reject as a wrong password, so it doesn't reveal which usernames exist.
- **Role checks:** every page checks the role, so a pharmacist can't prescribe and a doctor can't approve.
- **CSRF token:** on every form, so another website can't submit forms as a signed-in user.
- **Parameterised SQL:** user input is never pasted into a query string, which prevents SQL injection.

## CRUD map

| | Create | Read | Update | Delete |
|---|---|---|---|---|
| Patient (PG) | New patient | Records, search, A–Z list | Edit details | Not offered: patients have history |
| Allergy (PG) | Edit allergies | Record, safety check | Adding the same ingredient again updates it | Remove |
| Diagnosis (PG) | Patient record, or Consult | Record | | Remove, if it has no prescriptions |
| Prescription and dose template (PG) | Consult (up to 6 per visit) | Everywhere | Review decision | |
| Login (PG `AppUser`) | Created at app start | Sign in | | |
| History event (Mongo) | Add history event | Record | Replaced by a new event when a status changes | Mark entered in error |
| Visit (Mongo) | Consult | Record, note search | | |
| Audit (Mongo) | Consult, for each medicine sent | Review queue, Insights | `$push` the pharmacist's decision | |

## Project layout

```
README.md                     this file
medsafety_setup/              database setup scripts and INSTALLATION_GUIDE.md
  data_pipeline/             data-cleaning code and original table schemas (no datasets)
app/medsafe_app/              the Flask app; everything below is inside it

run.py                        start the app
requirements.txt              Python packages
.env.example                  copy to .env and add your PostgreSQL password
medsafe/__init__.py           app setup, CSRF check, outbox retry
medsafe/db.py                 PostgreSQL and MongoDB connections; runs the startup SQL, creates demo logins
medsafe/auth.py               sign-in, sign-out and role checks
medsafe/consult.py            Consult: the visit and its prescriptions, saved together
medsafe/doctor.py             prescribing logic used by Consult (/prescribe redirects there)
medsafe/safety.py             the safety check
medsafe/records.py            reading a patient's record from both databases
medsafe/exam.py               symptom and examination vocabulary
medsafe/patients.py           Patient records and their create/update actions
medsafe/pharmacist.py         Review queue, Dispensed
medsafe/reference.py          Drug reference
medsafe/insights.py           Insights
medsafe/api.py                search-as-you-type endpoints
medsafe/outbox.py             retry queue for MongoDB writes
sql/app_objects_postgres.sql  views, trigger, indexes, login table
templates/, static/           pages, CSS, small JavaScript
tools/check_db.py             ACID tests and query timing for the report
tools/bench_sql_vs_nosql.py    SQL vs MongoDB and drug-search index benchmarks
indexes/                      extra index experiments (not used by the app)
docs/                         test results, ER diagram, slides, walkthrough
```

## Limits

- **Demo logins only.** Sign-in is real (hashed passwords, role checks), but every demo account shares the password `medsafe123`, and there is no way to change or reset a password, no lockout after failed attempts, and no HTTPS (it runs on Flask's development server).
- **No transaction across the two databases.** The audit record is eventually consistent through the outbox, not written atomically with the prescription. Details are in [`acid_test_results.md`](app/medsafe_app/docs/acid_test_results.md).
- **MongoDB runs standalone**, so it can't run multi-document transactions. Each single-document write is still atomic.
- **Two doctors prescribing at the same moment** for the same patient could both pass the safety check (write skew). The pharmacist's review is the later check.
- **"Other clinic" medicines** from the mockup aren't stored yet (there is no table for medicines the patient reports themselves).
- **Public data with known errors.** Drug–disease links and interactions come from public datasets; alerts support a decision, they are not medical advice.
- **Experimental index not used.** `pgm_date` is a prototype; it isn't installed in the `medsafety` database.
- **All patients, NRICs, staff and hospitals are made up.**
