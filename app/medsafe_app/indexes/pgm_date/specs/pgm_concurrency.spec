# Concurrent sessions on one pgm index. Readers are forced onto pgm index
# scans; every count is what MVCC requires for that snapshot.

setup
{
  CREATE EXTENSION IF NOT EXISTS pgm_date;
  CREATE TABLE iso (id int, d date) WITH (autovacuum_enabled = off);
  INSERT INTO iso SELECT i, DATE '2020-01-01' + i % 10 FROM generate_series(1, 1000) i;
  CREATE INDEX iso_pgm ON iso USING pgm (d);
  CREATE FUNCTION fetch_rest(c refcursor) RETURNS int LANGUAGE plpgsql AS $$
    DECLARE n int := 0; x int;
    BEGIN
      LOOP FETCH c INTO x; EXIT WHEN NOT FOUND; n := n + 1; END LOOP;
      RETURN n;
    END $$;
}

teardown
{
  DROP TABLE iso;
  DROP FUNCTION fetch_rest(refcursor);
}

session s1
setup { SET enable_seqscan = off; SET enable_bitmapscan = off; }
step s1_begin   { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step s1_old     { SELECT count(*) AS old_date FROM iso WHERE d = '2020-01-05'; }
step s1_new     { SELECT count(*) AS new_date FROM iso WHERE d = '2030-01-01'; }
step s1_insert  { INSERT INTO iso SELECT 7000 + i, '2030-01-01' FROM generate_series(1, 700) i; }
step s1_cursor  { DECLARE c CURSOR FOR SELECT id FROM iso WHERE d = '2020-01-05'; }
step s1_fetch1  { FETCH 1 FROM c; }
step s1_fetchall { SELECT fetch_rest('c') AS rest; }
step s1_commit  { COMMIT; }

session s2
setup { SET enable_seqscan = off; SET enable_bitmapscan = off; }
step s2_begin   { BEGIN; }
step s2_insert  { INSERT INTO iso SELECT 5000 + i, '2030-01-01' FROM generate_series(1, 700) i; }
step s2_update  { UPDATE iso SET d = '2030-01-01' WHERE d = '2020-01-05' AND id < 300; }
step s2_delete  { DELETE FROM iso WHERE d = '2020-01-05'; }
step s2_vacuum  { VACUUM iso; }
step s2_delete_other { DELETE FROM iso WHERE d = '2020-01-07'; }
step s2_new     { SELECT count(*) AS new_date FROM iso WHERE d = '2030-01-01'; }
step s2_old     { SELECT count(*) AS old_date FROM iso WHERE d = '2020-01-05'; }
step s2_commit  { COMMIT; }

# read/insert: a snapshot does not see a concurrent insert; a new one does.
permutation s1_begin s1_new s2_insert s1_new s1_commit s1_new

# insert/insert: two open transactions append to the delta concurrently.
permutation s1_begin s2_begin s1_insert s2_insert s1_new s2_new s1_commit s2_commit s1_new

# update/read: the reader keeps seeing the old versions until it refreshes.
permutation s1_begin s1_old s1_new s2_update s1_old s1_new s1_commit s1_old s1_new

# delete + VACUUM while a snapshot still needs the rows: nothing it can see
# may be removed; after it ends, VACUUM removes the entries.
permutation s1_begin s1_old s2_delete s2_vacuum s1_old s1_commit s2_vacuum s1_old s2_old

# an open index cursor keeps returning rows across a concurrent delete + VACUUM.
permutation s1_begin s1_cursor s1_fetch1 s2_delete s2_vacuum s1_fetchall s1_commit s1_old

# VACUUM must not wait for an idle MVCC cursor: the dead tuples are older
# than the cursor's snapshot and share its posting page, so VACUUM needs a
# cleanup lock on the page the cursor is positioned on. (With the pin kept,
# this step would hang until the cursor's transaction ended.)
permutation s2_delete_other s1_begin s1_cursor s1_fetch1 s2_vacuum s1_fetchall s1_commit s2_old
