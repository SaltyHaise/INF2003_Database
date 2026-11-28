/*
 * pgm_insert.c — aminsert: append (key, TID) to the delta chain, after the
 * uniqueness check when the index is unique.
 *
 * Appends are serialised by the metapage's exclusive lock. Lock order is
 * metapage -> current tail -> new tail; scans and VACUUM never hold more
 * than one content lock, so this cannot deadlock with them. All page
 * changes of one append are a single generic WAL record.
 *
 * Uniqueness (as in nbtree's _bt_check_unique): a unique index serialises
 * "check, then append" with a heavyweight lock on the index, so two sessions
 * cannot both pass the check for one key. The check finds the index entries
 * for the key with an ordinary index scan, and probes each heap tuple with a
 * dirty snapshot. A live committed duplicate is an error. A duplicate whose
 * inserting or deleting transaction is still running is waited for, after
 * releasing the lock and before starting over. The cost is that a unique
 * insert reads the whole delta chain, like every pgm scan.
 */
#include "pgm.h"

#include "access/generic_xlog.h"
#include "access/relscan.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/fmgroids.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#define PGM_UNIQUE_LOCK_BLKNO	0	/* heavyweight page lock, never a buffer */

static void
pgm_append(Relation index, Datum *values, ItemPointer ht_ctid)
{
	Buffer		metabuf;
	Buffer		tailbuf = InvalidBuffer;
	Buffer		newbuf = InvalidBuffer;
	BlockNumber tail;
	GenericXLogState *state;
	PgmMetaPageData *meta;
	Page		target;
	PgmDeltaEntry *entries;
	uint16		count;

	metabuf = ReadBuffer(index, PGM_METAPAGE_BLKNO);
	LockBuffer(metabuf, BUFFER_LOCK_EXCLUSIVE);
	pgm_check_page(index, BufferGetPage(metabuf), PGM_METAPAGE_BLKNO, PGM_PAGE_META);
	tail = PgmPageGetMeta(BufferGetPage(metabuf))->delta_tail;

	if (tail != InvalidBlockNumber)
	{
		tailbuf = ReadBuffer(index, tail);
		LockBuffer(tailbuf, BUFFER_LOCK_EXCLUSIVE);
		pgm_check_page(index, BufferGetPage(tailbuf), tail, PGM_PAGE_DELTA);
	}
	if (tailbuf == InvalidBuffer ||
		PgmPageGetOpaque(BufferGetPage(tailbuf))->count >= PGM_DELTA_PER_PAGE)
		newbuf = ExtendBufferedRel(BMR_REL(index), MAIN_FORKNUM, NULL, EB_LOCK_FIRST);

	state = GenericXLogStart(index);
	meta = PgmPageGetMeta(GenericXLogRegisterBuffer(state, metabuf, 0));
	if (newbuf != InvalidBuffer)
	{
		BlockNumber newblk = BufferGetBlockNumber(newbuf);

		target = GenericXLogRegisterBuffer(state, newbuf, GENERIC_XLOG_FULL_IMAGE);
		pgm_init_page(target, PGM_PAGE_DELTA);
		if (tailbuf != InvalidBuffer)
			PgmPageGetOpaque(GenericXLogRegisterBuffer(state, tailbuf, 0))->next = newblk;
		else
			meta->delta_head = newblk;
		meta->delta_tail = newblk;
	}
	else
		target = GenericXLogRegisterBuffer(state, tailbuf, 0);

	count = PgmPageGetOpaque(target)->count;
	entries = (PgmDeltaEntry *) PageGetContents(target);
	entries[count].key = DatumGetInt32(values[0]);
	entries[count].tid = *ht_ctid;
	pgm_set_count(target, count + 1, sizeof(PgmDeltaEntry));
	meta->delta_count++;

	GenericXLogFinish(state);

	if (newbuf != InvalidBuffer)
		UnlockReleaseBuffer(newbuf);
	if (tailbuf != InvalidBuffer)
		UnlockReleaseBuffer(tailbuf);
	UnlockReleaseBuffer(metabuf);
}

/* The heap TIDs the index holds for one key: base postings and delta. */
static ItemPointerData *
tids_for_key(Relation index, Relation heapRel, int32 key, int *ntids)
{
	ScanKeyData skey;
	IndexScanDesc scan;
	ItemPointer tid;
	ItemPointerData *tids;
	int			cap = 8;

	ScanKeyInit(&skey, 1, BTEqualStrategyNumber,
				index->rd_opcintype[0] == DATEOID ? F_DATE_EQ : F_INT4EQ,
				Int32GetDatum(key));
	tids = palloc(cap * sizeof(ItemPointerData));
	*ntids = 0;

	/* pgm does not test visibility itself, so the snapshot only has to exist. */
	scan = index_beginscan(heapRel, index, SnapshotAny, NULL, 1, 0);
	index_rescan(scan, &skey, 1, NULL, 0);
	while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL)
	{
		if (*ntids == cap)
		{
			cap *= 2;
			tids = repalloc(tids, cap * sizeof(ItemPointerData));
		}
		tids[(*ntids)++] = *tid;
	}
	index_endscan(scan);
	return tids;
}

/*
 * Look for a heap tuple that conflicts with the new one. Returns
 * InvalidTransactionId if there is none, or the xid to wait for when a
 * possible duplicate is still being inserted or deleted (*token is its
 * speculative-insertion token, else 0). Raises the unique violation for a
 * committed live duplicate.
 *
 * UNIQUE_CHECK_PARTIAL is what ON CONFLICT's speculative insertion uses:
 * never wait or raise, just report in *maybe_dup that a duplicate may exist
 * (the executor then abandons the speculative tuple and retries).
 */
static TransactionId
unique_conflict(Relation index, Relation heapRel, Datum *values, bool *isnull,
				IndexUniqueCheck checkUnique, bool *maybe_dup,
				ItemPointerData *wait_tid, uint32 *token)
{
	int			ntids;
	ItemPointerData *tids = tids_for_key(index, heapRel, DatumGetInt32(values[0]), &ntids);

	for (int i = 0; i < ntids; i++)
	{
		SnapshotData dirty;
		bool		all_dead;

		InitDirtySnapshot(dirty);
		if (!table_index_fetch_tuple_check(heapRel, &tids[i], &dirty, &all_dead))
			continue;			/* dead or never visible: not a conflict */

		if (checkUnique == UNIQUE_CHECK_PARTIAL)
		{
			*maybe_dup = true;
			continue;
		}
		if (TransactionIdIsValid(dirty.xmin) || TransactionIdIsValid(dirty.xmax))
		{
			TransactionId xwait = TransactionIdIsValid(dirty.xmin) ? dirty.xmin : dirty.xmax;

			*wait_tid = tids[i];
			*token = dirty.speculativeToken;
			pfree(tids);
			return xwait;
		}

		{
			char	   *key_desc = BuildIndexValueDescription(index, values, isnull);

			ereport(ERROR,
					(errcode(ERRCODE_UNIQUE_VIOLATION),
					 errmsg("duplicate key value violates unique constraint \"%s\"",
							RelationGetRelationName(index)),
					 key_desc ? errdetail("Key %s already exists.", key_desc) : 0,
					 errtableconstraint(heapRel, RelationGetRelationName(index))));
		}
	}
	pfree(tids);
	return InvalidTransactionId;
}

bool
pgm_insert(Relation index, Datum *values, bool *isnull, ItemPointer ht_ctid,
		   Relation heapRel, IndexUniqueCheck checkUnique,
		   bool indexUnchanged, IndexInfo *indexInfo)
{
	bool		maybe_dup = false;

	if (isnull[0])
		return false;			/* NULLs are not indexed (amoptionalkey = false) */

	if (checkUnique == UNIQUE_CHECK_NO)
	{
		pgm_append(index, values, ht_ctid);
		return false;
	}

	/*
	 * UNIQUE_CHECK_EXISTING rechecks a deferrable constraint, and PostgreSQL
	 * lets only btree back a constraint, so it cannot be reached today.
	 */
	if (checkUnique == UNIQUE_CHECK_EXISTING)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("pgm indexes do not support deferred uniqueness checks")));

	for (;;)
	{
		TransactionId xwait;
		ItemPointerData wait_tid;
		uint32		token = 0;

		LockPage(index, PGM_UNIQUE_LOCK_BLKNO, ExclusiveLock);
		xwait = unique_conflict(index, heapRel, values, isnull, checkUnique,
								&maybe_dup, &wait_tid, &token);
		if (!TransactionIdIsValid(xwait))
		{
			pgm_append(index, values, ht_ctid);
			UnlockPage(index, PGM_UNIQUE_LOCK_BLKNO, ExclusiveLock);
			/* Only UNIQUE_CHECK_PARTIAL looks at this: true means "known unique". */
			return checkUnique == UNIQUE_CHECK_PARTIAL ? !maybe_dup : false;
		}

		/* Wait without holding the lock, or the other session could not finish. */
		UnlockPage(index, PGM_UNIQUE_LOCK_BLKNO, ExclusiveLock);
		if (token != 0)
			SpeculativeInsertionWait(xwait, token);
		else
			XactLockTableWait(xwait, heapRel, &wait_tid, XLTW_InsertIndexUnique);
	}
}
