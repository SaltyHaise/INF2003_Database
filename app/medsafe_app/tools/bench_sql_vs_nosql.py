#!/usr/bin/env python3
"""Rebuild the MedSafe report benchmarks on disposable database servers.

Requires Python 3.10+, psycopg[binary] 3 and pymongo 4. Load the standard PostgreSQL
setup, the app startup SQL, and the MongoDB setup on the same day first. All setup
checks must pass. Then, from app/medsafe_app:
  python tools/bench_sql_vs_nosql.py --pg-dsn "$PG_DSN" --mongo-uri "$MONGO_URI" \
    --confirm-disposable --output /path/outside/git/results.json
PG_DSN and MONGO_URI environment variables also supply defaults. MONGO_DB selects
the source Mongo database (default medsafety). It replaces PG schema
bench_sql_nosql and Mongo DB medsafety_benchmark on each build, not source data.
The app's drug index is temporarily dropped in a rolled-back transaction, then
restored: use isolated test servers because this takes index locks. Benchmark
copies have deliberately separate IDs and no cross-store foreign keys.

Method: one persistent client per DB; no psycopg automatic statement preparation;
30 warmups + 300 timed full-result reads per method; 1x once, 100x twice. No forced
plans. EXPLAIN results use server Execution Time; operation A/B/C timings include
client roundtrip, full cursor consumption and driver decoding. They are DIFFERENT
metrics. Fresh benchmark copies isolate benchmark indexes from the app schema.
Source notes are unchanged. Replica IDs and patients are distinct, so a single
patient's lab history does not multiply 100-fold. Corpus/index pages stay warm;
there is no CPU pinning, cache flushing, load generator or concurrency test.
"""
import argparse
import copy
import hashlib
import json
import os
import platform
import re
import statistics
import subprocess
import sys
import time
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path

import psycopg
import pymongo
from psycopg.types.json import Jsonb
from pymongo import MongoClient

SCHEMA = 'bench_sql_nosql'
MONGO_BENCH = 'medsafety_benchmark'
DRUG_SQL = '''SELECT d.DrugID, d.GenericName,
    (SELECT count(*) FROM PrescriptionTemplate t WHERE t.DrugID = d.DrugID) AS templates
    FROM Drug d WHERE d.GenericName ILIKE %(like)s
    ORDER BY (d.GenericName ILIKE %(start)s) DESC,
             similarity(d.GenericName, %(q)s) DESC, d.GenericName LIMIT 12'''
PLAIN_SQL = 'SELECT DrugID, GenericName FROM Drug WHERE GenericName ILIKE %s'
PATIENT_SQL = '''SELECT NRIC, Name, DOB, Sex FROM Patient
    WHERE Name ILIKE %(like)s OR NRIC ILIKE %(prefix)s
    ORDER BY (Name ILIKE %(start)s OR NRIC ILIKE %(prefix)s) DESC,
             similarity(Name, %(q)s) DESC, Name LIMIT 10'''
# Ordinal keys preserve array ordering, avoiding an alert x event Cartesian join.
AUDIT_SQL = '''SELECT json_build_object(
    '_id', r.id, 'nric', r.nric, 'diagnosisId', r.diagnosis_id, 'status', r.status,
    'drug', json_build_object('drugId',r.drug_id,'name',r.drug_name,
             'ingredients',r.ingredients,'dose',r.dose),
    'prescribedBy', json_build_object('doctorId',r.doctor_id,'name',r.doctor_name),
    'encounterId', r.encounter_id,
    'alerts', coalesce((SELECT json_agg(jsonb_build_object(
               'type',a.type,'severity',a.severity,'message',a.message) || a.details ORDER BY a.seq)
               FROM audit_alert a WHERE a.audit_id=r.id),'[]'::json),
    'events', coalesce((SELECT json_agg(jsonb_build_object(
               'at',e.at_time,'action',e.action,'by',jsonb_build_object(
                  'role',e.by_role,'id',e.by_id,'name',e.by_name)) || e.details ORDER BY e.seq)
               FROM audit_event e WHERE e.audit_id=r.id),'[]'::json))
    FROM audit r WHERE r.id=%s'''
NOTES_SQL = 'SELECT id,note FROM note WHERE note ILIKE %s'
LAB_SQL = '''SELECT DISTINCT ON (test) result FROM lab WHERE nric=%s
             ORDER BY test,collected_at DESC'''


def ready_json(x):
    """JSON-compatible values; BSON dates rendered as UTC ISO strings."""
    if isinstance(x, datetime):
        return x.astimezone(timezone.utc).isoformat()
    if isinstance(x, dict):
        return {k: ready_json(v) for k, v in x.items()}
    if isinstance(x, (list, tuple)):
        return [ready_json(v) for v in x]
    if isinstance(x, (str, int, float, bool)) or x is None:
        return x
    return str(x)


def command(args):
    try:
        return subprocess.check_output(args, text=True, stderr=subprocess.STDOUT).strip()
    except (OSError, subprocess.CalledProcessError) as exc:
        return str(exc)


def nodes(plan):
    return [plan['Node Type']] + [n for p in plan.get('Plans', []) for n in nodes(p)]


def explain_pg(conn, query, params, repeats):
    sql = 'EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) ' + query
    for _ in range(10):
        conn.execute(sql, params).fetchone()
    runs = [conn.execute(sql, params).fetchone()[0][0] for _ in range(repeats)]
    sample = sorted(runs, key=lambda x: x['Execution Time'])[len(runs)//2]
    return {'median_execution_ms': statistics.median(x['Execution Time'] for x in runs),
            'median_planning_ms': statistics.median(x['Planning Time'] for x in runs),
            'node_types': nodes(sample['Plan']), 'representative_plan': sample,
            'runs': runs}


def benchmark_search(conn, repeats):
    q = {'q': 'formin', 'like': '%formin%', 'start': 'formin%'}
    conn.execute('ANALYZE Drug')
    conn.execute('ANALYZE Patient')
    conn.execute('ANALYZE PrescriptionTemplate')
    assert conn.execute("SELECT to_regclass('ix_drug_name_trgm')").fetchone()[0]
    out = {'params': q, 'repeats': repeats,
           'app_sql': DRUG_SQL, 'plain_sql': PLAIN_SQL,
           'matching_drugs': conn.execute(PLAIN_SQL, ('%formin%',)).fetchall()}
    for name, sql, params in [('app', DRUG_SQL, q), ('plain', PLAIN_SQL, ('%formin%',))]:
        out[name] = {'with_index': explain_pg(conn, sql, params, repeats)}
        # psycopg Rollback restores the index even on a normal exit.
        with conn.transaction():
            conn.execute('DROP INDEX ix_drug_name_trgm')
            out[name]['without_index'] = explain_pg(conn, sql, params, repeats)
            raise psycopg.Rollback
    assert conn.execute("SELECT to_regclass('ix_drug_name_trgm')").fetchone()[0]
    out['patient_sql'] = PATIENT_SQL
    out['patients'] = {}
    for term in ('Deepa', 'S0'):
        p = {'q': term, 'like': f'%{term}%', 'start': f'{term}%', 'prefix': f'{term}%'}
        out['patients'][term] = explain_pg(conn, PATIENT_SQL, p, repeats)
    return out


def init_pg(conn):
    conn.execute(f'DROP SCHEMA IF EXISTS {SCHEMA} CASCADE')
    conn.execute(f'CREATE SCHEMA {SCHEMA}')
    conn.execute(f'SET search_path TO {SCHEMA},public')
    conn.execute('''CREATE TABLE audit (
        id bigint PRIMARY KEY,nric text NOT NULL,diagnosis_id int NOT NULL,status text NOT NULL,
        drug_id int NOT NULL,drug_name text NOT NULL,ingredients text[] NOT NULL,dose text NOT NULL,
        doctor_id int NOT NULL,doctor_name text NOT NULL,encounter_id text NOT NULL);
        CREATE TABLE audit_alert (
        audit_id bigint REFERENCES audit(id),seq int,type text,severity text,message text,details jsonb,
        PRIMARY KEY(audit_id,seq));
        CREATE TABLE audit_event (
        audit_id bigint REFERENCES audit(id),seq int,at_time timestamptz,action text,
        by_role text,by_id int,by_name text,details jsonb,PRIMARY KEY(audit_id,seq));
        CREATE TABLE note (id text PRIMARY KEY,note text NOT NULL);
        CREATE TABLE lab (id text PRIMARY KEY,nric text NOT NULL,test text NOT NULL,
                          collected_at timestamptz NOT NULL,result jsonb NOT NULL);
        CREATE INDEX note_trgm ON note USING gin(note gin_trgm_ops);
        CREATE INDEX lab_patient_test_date ON lab(nric,test,collected_at DESC)''')


def replica(doc, kind, i):
    doc = copy.deepcopy(doc)
    def ref(v, stride):
        return v + i*stride
    def event_id(v):
        return f'{i}:{v}'
    doc['nric'] = doc['nric'] if i == 0 else f"{doc['nric']}:copy{i}"
    if kind == 'audit':
        doc['_id'] = ref(doc['_id'], 182)
        doc['diagnosisId'] = ref(doc['diagnosisId'], 120)
        doc['encounterId'] = event_id(doc['encounterId'])
        for a in doc['alerts']:
            if 'withPrescriptionId' in a:
                a['withPrescriptionId'] = ref(a['withPrescriptionId'], 182)
    elif kind == 'encounters':
        doc['_id'] = event_id(doc['_id'])
        doc['consultation']['diagnosisIds'] = [ref(v, 120) for v in doc['consultation']['diagnosisIds']]
        doc['prescriptionIds'] = [ref(v, 182) for v in doc.get('prescriptionIds', [])]
    else:
        doc['_id'] = event_id(str(doc['_id']))
        if 'encounterId' in doc:
            doc['encounterId'] = event_id(doc['encounterId'])
    return doc


def copy_rows(conn, table, rows):
    with conn.cursor() as cur:
        with cur.copy(f'COPY {table} FROM STDIN') as cp:
            for row in rows:
                cp.write_row(row)


def build(conn, client, source, scale):
    init_pg(conn)
    client.drop_database(MONGO_BENCH)
    db = client[MONGO_BENCH]
    parents, alerts, events, notes, labs = [], [], [], [], []
    mongo_rows = {'audit': [], 'encounters': [], 'lab': []}
    for i in range(scale):
        for kind, docs in source.items():
            for orig in docs:
                d = replica(orig, kind, i)
                mongo_rows[kind].append(d)
                if kind == 'audit':
                    assert set(d) == {'_id','nric','diagnosisId','drug','prescribedBy',
                                      'status','alerts','events','encounterId'}
                    drug, by = d['drug'], d['prescribedBy']
                    parents.append((d['_id'],d['nric'],d['diagnosisId'],d['status'],
                                    drug['drugId'],drug['name'],drug['ingredients'],drug['dose'],
                                    by['doctorId'],by['name'],d['encounterId']))
                    for seq,a in enumerate(d['alerts']):
                        extra = {k:v for k,v in a.items() if k not in ('type','severity','message')}
                        alerts.append((d['_id'],seq,a['type'],a['severity'],a['message'],Jsonb(ready_json(extra))))
                    for seq,e in enumerate(d['events']):
                        b = e['by']
                        extra = {k:v for k,v in e.items() if k not in ('at','action','by')}
                        events.append((d['_id'],seq,e['at'],e['action'],b['role'],b['id'],b['name'],Jsonb(ready_json(extra))))
                elif kind == 'encounters':
                    notes.append((d['_id'],d['consultation']['note']))
                else:
                    labs.append((d['_id'],d['nric'],d['test'],d['collectedAt'],Jsonb(ready_json(d))))
    with conn.transaction():
        for table,rows in [('audit',parents),('audit_alert',alerts),('audit_event',events),
                           ('note',notes),('lab',labs)]:
            copy_rows(conn,table,rows)
    for kind,rows in mongo_rows.items():
        for start in range(0,len(rows),1000):
            db[kind].insert_many(rows[start:start+1000],ordered=True)
    # Restrict text index to notes, so $text and regex read the SAME corpus fields.
    db.encounters.create_index([('consultation.note','text')],name='note_text',default_language='english')
    db.lab.create_index([('nric',1),('test',1),('collectedAt',-1)],name='lab_patient_test_date')
    for table in ('audit','audit_alert','audit_event','note','lab'):
        conn.execute(f'VACUUM ANALYZE {table}')
    expected = {'audit':len(parents),'audit_alert':len(alerts),'audit_event':len(events),
                'note':len(notes),'lab':len(labs)}
    for table,count in expected.items():
        assert conn.execute(f'SELECT count(*) FROM {table}').fetchone()[0] == count
    assert db.audit.count_documents({}) == len(parents)
    assert db.encounters.count_documents({}) == len(notes)
    assert db.lab.count_documents({}) == len(labs)
    return db,expected


def timed(fn, warmups, repeats):
    for _ in range(warmups):
        fn()
    samples = []
    count = None
    for _ in range(repeats):
        start = time.perf_counter_ns()
        result = fn()
        samples.append((time.perf_counter_ns()-start)/1_000_000)
        n = len(result) if isinstance(result,list) else (0 if result is None else 1)
        assert count is None or n == count, 'result count changed during measurement'
        count = n
    return {'median_ms':statistics.median(samples),'p95_ms':sorted(samples)[int(.95*(len(samples)-1))],
            'result_count':count,'samples_ms':samples}


def mongo_find_explain(db, filt, natural=False):
    cmd = {'find':'encounters','filter':filt,'projection':{'_id':1,'consultation.note':1}}
    if natural:
        cmd['hint'] = {'$natural':1}
    return db.command('explain',cmd,verbosity='executionStats')


def lab_pipeline(nric):
    return [{'$match':{'nric':nric}}, {'$sort':{'collectedAt':-1}},
            {'$group':{'_id':'$test','result':{'$first':'$$ROOT'}}},
            {'$replaceRoot':{'newRoot':'$result'}}]


def run_operations(conn, db, warmups, repeats, rare, phrase, patient):
    out = {'timings':{},'plans':{},'counts':{}}
    mid = 36  # seed lisinopril: two alerts, one prescribed event
    expected = ready_json(db.audit.find_one({'_id':mid}))
    actual = conn.execute(AUDIT_SQL,(mid,)).fetchone()[0]
    # PG omits trailing fractional-second zeros in JSON timestamp text.
    for event in actual['events']:
        event['at'] = datetime.fromisoformat(event['at']).isoformat()
    assert actual == expected, 'PG reconstructed audit differs from Mongo audit'
    for name,fn in [('A.mongo',lambda:db.audit.find_one({'_id':mid})),
                    ('A.pg',lambda:conn.execute(AUDIT_SQL,(mid,)).fetchone()[0])]:
        out['timings'][name] = timed(fn,warmups,repeats)
    out['audit_target'] = {'id':mid,'alerts':len(expected['alerts']),'events':len(expected['events'])}
    out['plans']['A.pg'] = explain_pg(conn,AUDIT_SQL,(mid,),3)['representative_plan']
    for group,term in [('B1',rare),('B2',phrase)]:
        text_filter = {'$text':{'$search':f'"{term}"'}}
        regex_filter = {'consultation.note':{'$regex':re.escape(term),'$options':'i'}}
        def text_read():
            return list(db.encounters.find(text_filter,{'_id':1,'consultation.note':1}).batch_size(10000))
        def regex_read():
            return list(db.encounters.find(regex_filter,{'_id':1,'consultation.note':1})
                        .hint([('$natural',1)]).batch_size(10000))
        text_rows,regex_rows = text_read(),regex_read()
        pg_rows = conn.execute(NOTES_SQL,(f'%{term}%',)).fetchall()
        assert {r['_id'] for r in text_rows} == {r['_id'] for r in regex_rows} == {r[0] for r in pg_rows}, term
        out['counts'][group] = len(pg_rows)
        out['plans'][group+'.mongo_text'] = mongo_find_explain(db,text_filter)
        out['plans'][group+'.mongo_regex'] = mongo_find_explain(db,regex_filter,True)
        for method,fn in [('mongo_text',text_read),('mongo_regex',regex_read),
                          ('pg_trgm',lambda:conn.execute(NOTES_SQL,(f'%{term}%',)).fetchall())]:
            out['timings'][group+'.'+method] = timed(fn,warmups,repeats)
        out['plans'][group+'.pg_trgm'] = explain_pg(conn,NOTES_SQL,(f'%{term}%',),3)['representative_plan']
        with conn.transaction():
            conn.execute('DROP INDEX note_trgm')
            out['timings'][group+'.pg_noindex'] = timed(
                lambda:conn.execute(NOTES_SQL,(f'%{term}%',)).fetchall(),warmups,repeats)
            out['plans'][group+'.pg_noindex'] = explain_pg(conn,NOTES_SQL,(f'%{term}%',),3)['representative_plan']
            raise psycopg.Rollback
    pipeline = lab_pipeline(patient)
    def mongo_lab():
        return list(db.lab.aggregate(pipeline))
    def pg_lab():
        return conn.execute(LAB_SQL,(patient,)).fetchall()
    m_rows,p_rows = mongo_lab(),pg_lab()
    assert sorted((r['test'],ready_json(r)) for r in m_rows) == sorted((r[0]['test'],r[0]) for r in p_rows)
    out['lab_target'] = {'nric':patient,'history_rows':db.lab.count_documents({'nric':patient}),
                         'test_count':len(m_rows)}
    out['timings']['C.mongo'] = timed(mongo_lab,warmups,repeats)
    out['timings']['C.pg'] = timed(pg_lab,warmups,repeats)
    out['plans']['C.pg'] = explain_pg(conn,LAB_SQL,(patient,),3)['representative_plan']
    out['plans']['C.mongo'] = db.command('explain',{'aggregate':'lab','pipeline':pipeline,'cursor':{}},
                                        verbosity='executionStats')
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__,formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--pg-dsn',default=os.getenv('PG_DSN'))
    p.add_argument('--mongo-uri',default=os.getenv('MONGO_URI'))
    p.add_argument('--source-mongo-db',default=os.getenv('MONGO_DB','medsafety'))
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--confirm-disposable',action='store_true')
    p.add_argument('--warmups',type=int,default=30)
    p.add_argument('--repeats',type=int,default=300)
    p.add_argument('--explain-repeats',type=int,default=31)
    p.add_argument('--rare',default='spirometry')
    p.add_argument('--phrase',default='chest pain')
    a = p.parse_args()
    if not a.pg_dsn or not a.mongo_uri:
        p.error('supply --pg-dsn/PG_DSN and --mongo-uri/MONGO_URI')
    if not a.confirm_disposable or a.source_mongo_db == MONGO_BENCH:
        p.error('use --confirm-disposable on throwaway servers with source != benchmark DB')
    a.output.parent.mkdir(parents=True,exist_ok=True)
    with psycopg.connect(a.pg_dsn,autocommit=True,prepare_threshold=None) as conn, \
            MongoClient(a.mongo_uri,tz_aware=True,serverSelectionTimeoutMS=5000) as client:
        source_db = client[a.source_mongo_db]
        source = {'audit':list(source_db.prescription_audit.find().sort('_id',1)),
                  'encounters':list(source_db.encounters.find().sort('_id',1)),
                  'lab':list(source_db.lab_results.find().sort('_id',1))}
        assert {k:len(v) for k,v in source.items()} == {'audit':182,'encounters':249,'lab':458}
        assert conn.execute('SELECT count(*) FROM Drug').fetchone()[0] == 2202
        patient = conn.execute("SELECT NRIC FROM Patient WHERE Name='Deepa d/o Raju'").fetchone()[0]
        out = {'started_at':datetime.now(timezone.utc).isoformat(),
               'environment':{'postgres':conn.execute('SELECT version()').fetchone()[0],
                  'mongo':client.server_info(),'python':sys.version,'psycopg':psycopg.__version__,
                  'pymongo':pymongo.version,'os':platform.platform(),'uname':command(['uname','-a']),
                  'os_release':Path('/etc/os-release').read_text() if Path('/etc/os-release').exists() else None,
                  'cpu':command(['lscpu']),
                  'memory':command(['free','-b']),
                  'postgres_settings':dict(conn.execute("SELECT name,setting FROM pg_settings WHERE name IN "
                    "('shared_buffers','work_mem','jit','max_parallel_workers_per_gather','fsync',"
                    "'synchronous_commit','default_transaction_isolation')").fetchall())},
               'method':{'warmups':a.warmups,'timed_repeats':a.repeats,'rare':a.rare,
                         'phrase':a.phrase,'audit_id':36,'scale_factors':[1,100],
                         'runs':{'1x':1,'100x':2},'query_order':'A, B1, B2, C; Mongo before PG',
                         'prepare_threshold':None,'read_batch_size':10000},
               'source_sha256':hashlib.sha256(json.dumps(ready_json(source),sort_keys=True).encode()).hexdigest(),
               'search':benchmark_search(conn,a.explain_repeats),'runs':{}}
        for scale in (1,100):
            print(f'Building {scale}x data...',flush=True)
            db,counts = build(conn,client,source,scale)
            out.setdefault('scale_counts',{})[str(scale)] = counts
            for run in range(1,2 if scale==1 else 3):
                label = f'{scale}x_run{run}'
                print(f'Measuring {label}...',flush=True)
                out['runs'][label] = run_operations(conn,db,a.warmups,a.repeats,a.rare,a.phrase,patient)
                a.output.write_text(json.dumps(ready_json(out),indent=2)+'\n')
                print({k:round(v['median_ms'],4) for k,v in out['runs'][label]['timings'].items()},flush=True)
        source_after = {'audit':list(source_db.prescription_audit.find().sort('_id',1)),
                        'encounters':list(source_db.encounters.find().sort('_id',1)),
                        'lab':list(source_db.lab_results.find().sort('_id',1))}
        after_hash = hashlib.sha256(json.dumps(ready_json(source_after),sort_keys=True).encode()).hexdigest()
        assert after_hash == out['source_sha256'], 'source Mongo data changed'
        assert conn.execute("SELECT to_regclass('public.ix_drug_name_trgm')").fetchone()[0]
        assert conn.execute('SELECT count(*) FROM public.Drug').fetchone()[0] == 2202
        out['checks'] = {'source_mongo_unchanged':True,'drug_index_restored':True,
                         'drug_count_unchanged':True,'equal_audit_content':True,
                         'equal_note_id_sets':True,'equal_latest_lab_content':True}
        out['finished_at'] = datetime.now(timezone.utc).isoformat()
        a.output.write_text(json.dumps(ready_json(out),indent=2)+'\n')
        print(f'Raw samples, counts, plans and environment saved to {a.output}',flush=True)


if __name__ == '__main__':
    main()
