/*
 * pgm_scan.c — index scans.
 *
 * rescan folds all quals into one inclusive key range [lo, hi]. The first
 * gettuple/getbitmap call then uses the PGM model to locate the first and
 * one-past-last matching distinct keys; their posting runs give a contiguous
 * TID range in the base. The scan returns those TIDs, then every delta
 * entry inside [lo, hi]. (Searching in the first fetch rather than in
 * rescan, like btree, keeps the page accesses inside the executor node's
 * instrumentation.)
 *
 * Results are exact (xs_recheck = false). The model only narrows the
 * binary search; positions are always verified against the stored keys.
 *
 * Under a non-MVCC snapshot, the scan keeps the posting or delta page whose
 * TIDs it is returning pinned. VACUUM needs a cleanup lock to invalidate
 * TIDs, so it cannot remove (and let the heap reuse) a TID the scan is about
 * to return. Under an MVCC snapshot the pin is dropped once the TIDs are
 * copied, as in nbtree: a TID can only be removed if its deleter is older
 * than the snapshot, so a tuple later placed in the same slot is invisible
 * to it. Holding the pin would let an idle cursor stall VACUUM.
 */
#include "pgm.h"

#include "access/relscan.h"
#include "access/stratnum.h"
#include "miscadmin.h"
#include "nodes/tidbitmap.h"
#include "pgstat.h"
#include "storage/bufmgr.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

typedef enum PgmScanPhase
{
	PGM_SCAN_START,				/* quals set; search not done yet */
	PGM_SCAN_BASE,
	PGM_SCAN_DELTA,
	PGM_SCAN_DONE,
} PgmScanPhase;

typedef struct PgmScanOpaqueData
{
	PgmMetaPageData meta;		/* copied at rescan */
	MemoryContext cxt;			/* scan-lifetime context (from beginscan) */
	PgmSegment *segs;			/* model segments, read once per scan */

	int64		lo;				/* inclusive key range of the current quals */
	int64		hi;

	PgmScanPhase phase;
	uint32		next_tid;		/* base postings [next_tid, end_tid) to visit */
	uint32		end_tid;
	BlockNumber next_delta;		/* next delta page to visit */

	Buffer		buf;			/* pinned page the current batch came from */
	Buffer		keybuf;			/* key page used during rescan */
	ItemPointerData *batch;
	int			nbatch;
	int			ibatch;
} PgmScanOpaqueData;

typedef PgmScanOpaqueData *PgmScanOpaque;

#define PGM_BATCH_SIZE Max(PGM_TIDS_PER_PAGE, PGM_DELTA_PER_PAGE)

static void
corrupt(Relation index, const char *what)
{
	ereport(ERROR,
			(errcode(ERRCODE_INDEX_CORRUPTED),
			 errmsg("index \"%s\" is corrupted: %s", RelationGetRelationName(index), what),
			 errhint("Please REINDEX it.")));
}

static void
release_buf(Buffer *buf)
{
	if (*buf != InvalidBuffer)
	{
		ReleaseBuffer(*buf);
		*buf = InvalidBuffer;
	}
}

IndexScanDesc
pgm_beginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan = RelationGetIndexScan(index, nkeys, norderbys);
	PgmScanOpaque so = palloc0(sizeof(PgmScanOpaqueData));

	so->phase = PGM_SCAN_DONE;
	so->buf = InvalidBuffer;
	so->keybuf = InvalidBuffer;
	so->cxt = CurrentMemoryContext;
	so->batch = palloc(PGM_BATCH_SIZE * sizeof(ItemPointerData));
	scan->opaque = so;
	return scan;
}

static PgmSegment *
read_segments(Relation index, const PgmMetaPageData *meta, MemoryContext cxt)
{
	PgmSegment *segs = MemoryContextAllocExtended(cxt, meta->n_segments * sizeof(PgmSegment),
												  MCXT_ALLOC_HUGE);
	uint32		copied = 0;

	for (BlockNumber b = 0; b < meta->model_pages; b++)
	{
		BlockNumber blk = meta->model_start + b;
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		uint16		cnt;

		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		pgm_check_page(index, page, blk, PGM_PAGE_MODEL);
		cnt = PgmPageGetOpaque(page)->count;
		if (cnt > PGM_SEGS_PER_PAGE || cnt > meta->n_segments - copied)
			corrupt(index, "too many model segments");
		memcpy(segs + copied, PageGetContents(page), cnt * sizeof(PgmSegment));
		copied += cnt;
		UnlockReleaseBuffer(buf);
	}
	if (copied != meta->n_segments)
		corrupt(index, "model segment count mismatch");
	return segs;
}

/* Key entry i of the base. Reuses the pinned page in so->keybuf. */
static PgmKeyEntry
read_key(Relation index, PgmScanOpaque so, uint32 i)
{
	BlockNumber blk = so->meta.key_start + i / PGM_KEYS_PER_PAGE;
	uint32		slot = i % PGM_KEYS_PER_PAGE;
	Page		page;
	PgmKeyEntry entry;

	if (so->keybuf == InvalidBuffer || BufferGetBlockNumber(so->keybuf) != blk)
	{
		release_buf(&so->keybuf);
		so->keybuf = ReadBuffer(index, blk);
	}
	LockBuffer(so->keybuf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(so->keybuf);
	pgm_check_page(index, page, blk, PGM_PAGE_KEYS);
	if (slot >= PgmPageGetOpaque(page)->count)
		corrupt(index, "key page too short");
	entry = ((PgmKeyEntry *) PageGetContents(page))[slot];
	LockBuffer(so->keybuf, BUFFER_LOCK_UNLOCK);
	return entry;
}

static uint32
search_keys(Relation index, PgmScanOpaque so, int64 x, uint32 lo, uint32 hi)
{
	while (lo < hi)
	{
		uint32		mid = lo + (hi - lo) / 2;

		if (read_key(index, so, mid).key < x)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/*
 * First base position p with keys[p] >= x (n_keys if none). The model gives
 * a window; the answer is checked against its neighbours, and a full binary
 * search is the fallback, so a model fault can never lose rows.
 */
static uint32
key_lower_bound(Relation index, PgmScanOpaque so, const PgmModel *model, int64 x)
{
	uint32		n = so->meta.n_keys;
	size_t		wlo;
	size_t		whi;
	uint32		p;

	pgm_model_search(model, x, &wlo, &whi);
	wlo = Min(wlo, (size_t) n);
	whi = Min(Max(whi, wlo), (size_t) n);
	p = search_keys(index, so, x, (uint32) wlo, (uint32) whi);

	if ((p > 0 && read_key(index, so, p - 1).key >= x) ||
		(p < n && read_key(index, so, p).key < x))
	{
		elog(WARNING, "pgm index \"%s\": model window missed key " INT64_FORMAT ", using binary search",
			 RelationGetRelationName(index), x);
		p = search_keys(index, so, x, 0, n);
	}
	return p;
}

static uint32
position_first_tid(Relation index, PgmScanOpaque so, uint32 p)
{
	uint32		t = p < so->meta.n_keys ? read_key(index, so, p).first_tid : so->meta.n_tids;

	if (t > so->meta.n_tids)
		corrupt(index, "posting offset out of range");
	return t;
}

/* Locate the base TID range for [so->lo, so->hi]. */
static void
locate_base_range(Relation index, PgmScanOpaque so)
{
	PgmModel   *model;
	int			rc;

	if (so->segs == NULL)
		so->segs = read_segments(index, &so->meta, so->cxt);

	rc = pgm_model_load(so->meta.epsilon, so->meta.n_keys, so->meta.first_key,
						so->segs, so->meta.n_segments,
						so->meta.levels, so->meta.n_levels, &model);
	if (rc == PGM_ERR_NOMEM)
		ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("out of memory")));
	if (rc != PGM_OK)
		corrupt(index, pgm_model_strerror(rc));

	PG_TRY();
	{
		uint32		s = key_lower_bound(index, so, model, so->lo);
		uint32		e = key_lower_bound(index, so, model, so->hi + 1);

		so->next_tid = position_first_tid(index, so, s);
		so->end_tid = Max(so->next_tid, position_first_tid(index, so, e));
	}
	PG_FINALLY();
	{
		pgm_model_free(model);
		release_buf(&so->keybuf);
	}
	PG_END_TRY();
}

void
pgm_rescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
	PgmScanOpaque so = (PgmScanOpaque) scan->opaque;
	bool		empty = false;

	release_buf(&so->buf);
	so->nbatch = so->ibatch = 0;
	so->phase = PGM_SCAN_DONE;

	if (keys && scan->numberOfKeys > 0)
		memcpy(scan->keyData, keys, scan->numberOfKeys * sizeof(ScanKeyData));

	/* Fold the AND-ed quals into one inclusive range (int64: no overflow). */
	so->lo = PG_INT32_MIN;
	so->hi = PG_INT32_MAX;
	for (int i = 0; i < scan->numberOfKeys; i++)
	{
		ScanKey		sk = &scan->keyData[i];
		int64		x;

		if (sk->sk_flags & SK_ISNULL)
		{
			empty = true;		/* comparison with NULL matches nothing */
			continue;
		}
		if (sk->sk_flags & (SK_ROW_HEADER | SK_SEARCHARRAY | SK_SEARCHNULL | SK_SEARCHNOTNULL))
			elog(ERROR, "pgm: unsupported scan key flags 0x%x", sk->sk_flags);

		x = DatumGetInt32(sk->sk_argument);
		switch (sk->sk_strategy)
		{
			case BTLessStrategyNumber:
				so->hi = Min(so->hi, x - 1);
				break;
			case BTLessEqualStrategyNumber:
				so->hi = Min(so->hi, x);
				break;
			case BTEqualStrategyNumber:
				so->lo = Max(so->lo, x);
				so->hi = Min(so->hi, x);
				break;
			case BTGreaterEqualStrategyNumber:
				so->lo = Max(so->lo, x);
				break;
			case BTGreaterStrategyNumber:
				so->lo = Max(so->lo, x + 1);
				break;
			default:
				elog(ERROR, "pgm: unsupported strategy %d", sk->sk_strategy);
		}
	}
	if (empty || so->lo > so->hi)
		return;					/* contradictory or NULL quals: no rows */
	so->phase = PGM_SCAN_START;
}

/* The index search proper: done once per rescan, on the first fetch. */
static void
start_scan(IndexScanDesc scan)
{
	PgmScanOpaque so = (PgmScanOpaque) scan->opaque;
	Relation	index = scan->indexRelation;

	pgstat_count_index_scan(index);
	if (scan->instrument)
		scan->instrument->nsearches++;

	pgm_read_meta(index, &so->meta);	/* fresh delta head on every rescan */
	so->next_tid = so->end_tid = 0;
	if (so->meta.n_keys > 0)
		locate_base_range(index, so);
	so->next_delta = so->meta.delta_head;
	so->phase = PGM_SCAN_BASE;
}

/*
 * Fill so->batch with the next page's matching live TIDs and keep that page
 * pinned in so->buf. Returns false when the scan is exhausted.
 */
static bool
next_batch(IndexScanDesc scan)
{
	PgmScanOpaque so = (PgmScanOpaque) scan->opaque;
	Relation	index = scan->indexRelation;

	so->nbatch = so->ibatch = 0;
	release_buf(&so->buf);

	if (so->phase == PGM_SCAN_START)
		start_scan(scan);

	while (so->phase == PGM_SCAN_BASE && so->next_tid < so->end_tid)
	{
		uint32		page_no = so->next_tid / PGM_TIDS_PER_PAGE;
		uint32		first = so->next_tid % PGM_TIDS_PER_PAGE;
		uint32		stop = Min(so->end_tid - page_no * PGM_TIDS_PER_PAGE, PGM_TIDS_PER_PAGE);
		BlockNumber blk = so->meta.post_start + page_no;
		Page		page;
		ItemPointer tids;

		CHECK_FOR_INTERRUPTS();
		so->buf = ReadBuffer(index, blk);
		LockBuffer(so->buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(so->buf);
		pgm_check_page(index, page, blk, PGM_PAGE_POSTING);
		if (stop > PgmPageGetOpaque(page)->count)
			corrupt(index, "posting page too short");
		tids = (ItemPointer) PageGetContents(page);
		for (uint32 i = first; i < stop; i++)
			if (ItemPointerIsValid(&tids[i]))
				so->batch[so->nbatch++] = tids[i];
		LockBuffer(so->buf, BUFFER_LOCK_UNLOCK);
		if (IsMVCCSnapshot(scan->xs_snapshot))
			release_buf(&so->buf);

		so->next_tid = page_no * PGM_TIDS_PER_PAGE + stop;
		if (so->nbatch > 0)
			return true;
		release_buf(&so->buf);
	}
	if (so->phase == PGM_SCAN_BASE)
		so->phase = PGM_SCAN_DELTA;

	while (so->phase == PGM_SCAN_DELTA && so->next_delta != InvalidBlockNumber)
	{
		BlockNumber blk = so->next_delta;
		Page		page;
		PgmDeltaEntry *entries;
		uint16		count;

		CHECK_FOR_INTERRUPTS();
		so->buf = ReadBuffer(index, blk);
		LockBuffer(so->buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(so->buf);
		pgm_check_page(index, page, blk, PGM_PAGE_DELTA);
		count = PgmPageGetOpaque(page)->count;
		if (count > PGM_DELTA_PER_PAGE)
			corrupt(index, "delta page overfull");
		entries = (PgmDeltaEntry *) PageGetContents(page);
		for (uint16 i = 0; i < count; i++)
			if (entries[i].key >= so->lo && entries[i].key <= so->hi &&
				ItemPointerIsValid(&entries[i].tid))
				so->batch[so->nbatch++] = entries[i].tid;
		so->next_delta = PgmPageGetOpaque(page)->next;
		LockBuffer(so->buf, BUFFER_LOCK_UNLOCK);
		if (IsMVCCSnapshot(scan->xs_snapshot))
			release_buf(&so->buf);

		if (so->nbatch > 0)
			return true;
		release_buf(&so->buf);
	}
	so->phase = PGM_SCAN_DONE;
	return false;
}

bool
pgm_gettuple(IndexScanDesc scan, ScanDirection dir)
{
	PgmScanOpaque so = (PgmScanOpaque) scan->opaque;

	if (!ScanDirectionIsForward(dir))
		elog(ERROR, "pgm index does not support backward scans");

	while (so->ibatch >= so->nbatch)
	{
		if (!next_batch(scan))
			return false;
	}
	scan->xs_heaptid = so->batch[so->ibatch++];
	scan->xs_recheck = false;
	return true;
}

int64
pgm_getbitmap(IndexScanDesc scan, TIDBitmap *tbm)
{
	PgmScanOpaque so = (PgmScanOpaque) scan->opaque;
	int64		ntids = 0;

	while (next_batch(scan))
	{
		tbm_add_tuples(tbm, so->batch, so->nbatch, false);
		ntids += so->nbatch;
	}
	return ntids;
}

void
pgm_endscan(IndexScanDesc scan)
{
	PgmScanOpaque so = (PgmScanOpaque) scan->opaque;

	release_buf(&so->buf);
	release_buf(&so->keybuf);
	if (so->segs)
		pfree(so->segs);
	pfree(so->batch);
	pfree(so);
}
