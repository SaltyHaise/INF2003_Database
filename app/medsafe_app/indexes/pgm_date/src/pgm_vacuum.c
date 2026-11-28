/*
 * pgm_vacuum.c — ambulkdelete and amvacuumcleanup.
 *
 * Dead TIDs are invalidated in place on posting and delta pages (one
 * generic WAL record per modified page). Key and model pages never change,
 * and no page is reclaimed: REINDEX compacts the index.
 */
#include "pgm.h"

#include "access/generic_xlog.h"
#include "commands/vacuum.h"
#include "storage/bufmgr.h"
#include "utils/rel.h"

static ItemPointer
page_tid(Page page, uint16 flags, uint16 i)
{
	if (flags == PGM_PAGE_POSTING)
		return &((ItemPointer) PageGetContents(page))[i];
	return &((PgmDeltaEntry *) PageGetContents(page))[i].tid;
}

/*
 * Process one posting or delta page; returns its next pointer. With a
 * callback, dead TIDs are invalidated under a cleanup lock, which waits for
 * any scan still holding a pin on the page. Without one, live TIDs are
 * only counted.
 */
static BlockNumber
vacuum_page(IndexVacuumInfo *info, IndexBulkDeleteResult *stats, BlockNumber blk,
			uint16 flags, IndexBulkDeleteCallback callback, void *callback_state)
{
	Relation	index = info->index;
	Buffer		buf;
	Page		page;
	uint16		count;
	BlockNumber next;
	uint16		dead[Max(PGM_TIDS_PER_PAGE, PGM_DELTA_PER_PAGE)];
	int			ndead = 0;

	vacuum_delay_point(false);

	buf = ReadBufferExtended(index, MAIN_FORKNUM, blk, RBM_NORMAL, info->strategy);
	if (callback)
		LockBufferForCleanup(buf);
	else
		LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	pgm_check_page(index, page, blk, flags);
	count = PgmPageGetOpaque(page)->count;
	next = PgmPageGetOpaque(page)->next;
	if (count > (flags == PGM_PAGE_POSTING ? PGM_TIDS_PER_PAGE : PGM_DELTA_PER_PAGE))
		ereport(ERROR,
				(errcode(ERRCODE_INDEX_CORRUPTED),
				 errmsg("index \"%s\" has an overfull page at block %u",
						RelationGetRelationName(index), blk)));

	for (uint16 i = 0; i < count; i++)
	{
		ItemPointer tid = page_tid(page, flags, i);

		if (!ItemPointerIsValid(tid))
			continue;
		if (callback && callback(tid, callback_state))
			dead[ndead++] = i;
		else
			stats->num_index_tuples += 1;
	}

	if (ndead > 0)
	{
		GenericXLogState *state = GenericXLogStart(index);
		Page		wpage = GenericXLogRegisterBuffer(state, buf, 0);

		for (int i = 0; i < ndead; i++)
			ItemPointerSetInvalid(page_tid(wpage, flags, dead[i]));
		GenericXLogFinish(state);
		stats->tuples_removed += ndead;
	}

	UnlockReleaseBuffer(buf);
	return next;
}

static void
visit_all(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
		  IndexBulkDeleteCallback callback, void *callback_state)
{
	PgmMetaPageData meta;
	BlockNumber blk;

	pgm_read_meta(info->index, &meta);
	stats->num_index_tuples = 0;
	for (BlockNumber b = 0; b < meta.post_pages; b++)
		vacuum_page(info, stats, meta.post_start + b, PGM_PAGE_POSTING, callback, callback_state);
	for (blk = meta.delta_head; blk != InvalidBlockNumber;)
		blk = vacuum_page(info, stats, blk, PGM_PAGE_DELTA, callback, callback_state);

	stats->num_pages = RelationGetNumberOfBlocks(info->index);
	stats->estimated_count = false;
}

IndexBulkDeleteResult *
pgm_bulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
			   IndexBulkDeleteCallback callback, void *callback_state)
{
	if (stats == NULL)
		stats = palloc0(sizeof(IndexBulkDeleteResult));
	visit_all(info, stats, callback, callback_state);
	return stats;
}

IndexBulkDeleteResult *
pgm_vacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats)
{
	PgmMetaPageData meta;

	if (info->analyze_only)
		return stats;

	if (stats == NULL)
	{
		/* No bulk delete ran in this VACUUM: just count live entries. */
		stats = palloc0(sizeof(IndexBulkDeleteResult));
		visit_all(info, stats, NULL, NULL);
	}

	pgm_read_meta(info->index, &meta);
	if (meta.delta_count > 0 && meta.delta_count * 10 > meta.n_tids)
		ereport(info->message_level,
				(errmsg("index \"%s\": " UINT64_FORMAT " entries are in the unsorted delta (base has %u)",
						RelationGetRelationName(info->index), meta.delta_count, meta.n_tids),
				 errhint("REINDEX rebuilds the PGM model over all entries.")));
	return stats;
}
