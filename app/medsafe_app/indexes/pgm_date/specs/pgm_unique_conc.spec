# Concurrent inserts into a unique pgm index: a session that finds a
# duplicate whose transaction is still open waits for it, then re-checks.

setup
{
  CREATE EXTENSION IF NOT EXISTS pgm_date;
  CREATE TABLE uq (id int, v text) WITH (autovacuum_enabled = off);
  INSERT INTO uq SELECT i, 'base' FROM generate_series(1, 100) i;
  CREATE UNIQUE INDEX uq_pgm ON uq USING pgm (id);
}

teardown
{
  DROP TABLE uq;
}

session s1
step s1_begin   { BEGIN; }
step s1_insert  { INSERT INTO uq VALUES (500, 's1'); }
step s1_delete  { DELETE FROM uq WHERE id = 5; }
step s1_update  { UPDATE uq SET id = 600 WHERE id = 6; }
step s1_commit  { COMMIT; }
step s1_rollback { ROLLBACK; }

session s2
step s2_insert  { INSERT INTO uq VALUES (500, 's2'); }
step s2_other   { INSERT INTO uq VALUES (502, 's2'); }
step s2_reuse5  { INSERT INTO uq VALUES (5, 's2'); }
step s2_reuse6  { INSERT INTO uq VALUES (6, 's2'); }
step s2_take600 { INSERT INTO uq VALUES (600, 's2'); }
step s2_rows    { SELECT id, v FROM uq WHERE id IN (5, 6, 500, 501, 502, 600) ORDER BY id, v; }

# the first inserter commits: the waiting session then fails
permutation s1_begin s1_insert s2_insert s1_commit s2_rows

# the first inserter rolls back: the waiting session then succeeds
permutation s1_begin s1_insert s2_insert s1_rollback s2_rows

# different keys never wait for each other
permutation s1_begin s1_insert s2_other s1_commit s2_rows

# a key being deleted: the waiter succeeds if the delete commits, fails if it rolls back
permutation s1_begin s1_delete s2_reuse5 s1_commit s2_rows
permutation s1_begin s1_delete s2_reuse5 s1_rollback s2_rows

# a key being moved by an update: the old key frees on commit, the new one is taken
permutation s1_begin s1_update s2_reuse6 s1_commit s2_rows
permutation s1_begin s1_update s2_take600 s1_commit s2_rows
permutation s1_begin s1_update s2_take600 s1_rollback s2_rows
