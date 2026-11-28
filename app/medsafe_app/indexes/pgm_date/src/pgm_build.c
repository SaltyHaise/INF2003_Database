/*
 * pgm_build.c — ambuild and ambuildempty.
 *
 * Build collects (key, heap TID) for every non-NULL row, sorts them in
 * memory (peak about 34 bytes per row: the 12-byte entries plus the key,
 * model-input and TID arrays; a documented v1 limit), trains the PGM model on
 * the distinct keys, and writes all pages through the bulk-write facility,
 * which WAL-logs full pages when the relation needs WAL.
 */
#include "pgm.h"

#include "access/tableam.h"
#include "miscadmin.h"
#include "storage/bulk_write.h"
#include "utils/memutils.h"
#include "utils/rel.h"

typedef struct BuildEntry
{
	int32		key;
	ItemPointerData tid;
	bool		dead;			/* recently dead: indexed, but not a duplicate */
} BuildEntry;

typedef struct BuildState
{
	BuildEntry *entries;
	Size		n;
	Size		cap;
} BuildState;

static void
build_callback(Relation index, ItemPointer tid, Datum *values, bool *isnull,
			   bool tupleIsAlive, void *state)
{
	BuildState *bs = (BuildState *) state;

	if (isnull[0])
		return;					/* NULLs are not indexed (amoptionalkey = false) */

	if (bs->n == PG_UINT32_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("pgm index cannot hold more than %u entries", PG_UINT32_MAX)));
	if (bs->n == bs->cap)
	{
		bs->cap *= 2;
		bs->entries = repalloc_huge(bs->entries, bs->cap * sizeof(BuildEntry));
	}
	bs->entries[bs->n].key = DatumGetInt32(values[0]);
	bs->entries[bs->n].tid = *tid;
	bs->entries[bs->n].dead = !tupleIsAlive;
	bs->n++;
}

static int
build_entry_cmp(const void *a, const void *b)
{
	BuildEntry	x = *(const BuildEntry *) a;
	BuildEntry	y = *(const BuildEntry *) b;

	if (x.key != y.key)
		return x.key < y.key ? -1 : 1;
	return ItemPointerCompare(&x.tid, &y.tid);
}

/* CREATE UNIQUE INDEX: two live rows with one key are an error. */
static void
check_build_unique(Relation heap, Relation index, const BuildEntry *e, Size n)
{
	bool		seen_live = false;

	for (Size i = 0; i < n; i++)
	{
		if (i == 0 || e[i].key != e[i - 1].key)
			seen_live = false;
		if (e[i].dead)
			continue;			/* dead rows are indexed but never duplicates */
		if (seen_live)
		{
			Datum		value = Int32GetDatum(e[i].key);
			bool		isnull = false;
			char	   *key_desc = BuildIndexValueDescription(index, &value, &isnull);

			ereport(ERROR,
					(errcode(ERRCODE_UNIQUE_VIOLATION),
					 errmsg("could not create unique index \"%s\"",
							RelationGetRelationName(index)),
					 key_desc ? errdetail("Key %s is duplicated.", key_desc) : 0,
					 errtableconstraint(heap, RelationGetRelationName(index))));
		}
		seen_live = true;
	}
}

static int
index_epsilon(Relation index)
{
	PgmOptions *opts = (PgmOptions *) index->rd_options;

	return opts ? opts->epsilon : PGM_DEFAULT_EPSILON;
}

/*
 * Train the model on keys[0..n) and copy it into meta and *segs_out. The
 * C++ model is freed on every path, including ERROR.
 */
static void
train_model(int epsilon, const int64 *keys, uint32 n, PgmMetaPageData *meta,
			PgmSegment **segs_out)
{
	PgmModel   *model;
	int			rc = pgm_model_build(epsilon, keys, n, &model);

	if (rc != PGM_OK)
		ereport(ERROR,
				(errcode(rc == PGM_ERR_NOMEM ? ERRCODE_OUT_OF_MEMORY : ERRCODE_INTERNAL_ERROR),
				 errmsg("could not build PGM model: %s", pgm_model_strerror(rc))));

	PG_TRY();
	{
		PgmModelInfo info;
		PgmSegment *segs;

		pgm_model_info(model, &info);
		if (info.n_levels > PGM_MAX_LEVELS)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("PGM model has %u levels, more than the maximum %d",
							info.n_levels, PGM_MAX_LEVELS)));
		segs = palloc_extended(info.n_segments * sizeof(PgmSegment), MCXT_ALLOC_HUGE);
		pgm_model_export(model, segs, meta->levels);
		meta->n_segments = info.n_segments;
		meta->n_levels = info.n_levels;
		meta->first_key = info.first_key;
		*segs_out = segs;
	}
	PG_FINALLY();
	{
		pgm_model_free(model);
	}
	PG_END_TRY();
}

/* Write n fixed-size entries onto consecutive pages; returns pages written. */
static BlockNumber
write_array(BulkWriteState *bulk, BlockNumber start, uint16 flags,
			const void *data, Size n, Size entry_size, uint32 per_page)
{
	BlockNumber blk = start;

	for (Size i = 0; i < n; i += per_page)
	{
		uint16		cnt = (uint16) Min((Size) per_page, n - i);
		BulkWriteBuffer buf = smgr_bulk_get_buf(bulk);
		Page		page = (Page) buf;

		pgm_init_page(page, flags);
		memcpy(PageGetContents(page), (const char *) data + i * entry_size, cnt * entry_size);
		pgm_set_count(page, cnt, entry_size);
		smgr_bulk_write(bulk, blk++, buf, true);
	}
	return blk - start;
}

IndexBuildResult *
pgm_build(Relation heap, Relation index, IndexInfo *indexInfo)
{
	BuildState	bs;
	double		reltuples;
	PgmKeyEntry *keys;
	int64	   *keys64;
	ItemPointerData *tids;
	uint32		nkeys = 0;
	uint32		ntids;
	PgmSegment *segs = NULL;
	BulkWriteState *bulk;
	BulkWriteBuffer metabuf;
	PgmMetaPageData *meta;
	BlockNumber blk = PGM_METAPAGE_BLKNO + 1;
	IndexBuildResult *result;

	if (RelationGetNumberOfBlocks(index) != 0)
		elog(ERROR, "index \"%s\" already contains data", RelationGetRelationName(index));
	if (indexInfo->ii_Unique && indexInfo->ii_NullsNotDistinct)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("pgm indexes do not support NULLS NOT DISTINCT"),
				 errdetail("NULLs are not indexed, so they cannot be checked for uniqueness.")));

	bs.n = 0;
	bs.cap = 1024;
	bs.entries = palloc_extended(bs.cap * sizeof(BuildEntry), MCXT_ALLOC_HUGE);
	reltuples = table_index_build_scan(heap, index, indexInfo, true, true,
									   build_callback, &bs, NULL);

	ntids = (uint32) bs.n;		/* build_callback enforces the limit */

	qsort(bs.entries, ntids, sizeof(BuildEntry), build_entry_cmp);
	if (indexInfo->ii_Unique)
		check_build_unique(heap, index, bs.entries, ntids);

	/* Split into distinct keys (with their posting-run starts) and TIDs. */
	keys = palloc_extended(Max(ntids, 1) * sizeof(PgmKeyEntry), MCXT_ALLOC_HUGE);
	keys64 = palloc_extended(Max(ntids, 1) * sizeof(int64), MCXT_ALLOC_HUGE);
	tids = palloc_extended(Max(ntids, 1) * sizeof(ItemPointerData), MCXT_ALLOC_HUGE);
	for (uint32 i = 0; i < ntids; i++)
	{
		tids[i] = bs.entries[i].tid;
		if (i == 0 || bs.entries[i].key != bs.entries[i - 1].key)
		{
			keys[nkeys].key = bs.entries[i].key;
			keys[nkeys].first_tid = i;
			keys64[nkeys] = bs.entries[i].key;
			nkeys++;
		}
	}
	pfree(bs.entries);

	bulk = smgr_bulk_start_rel(index, MAIN_FORKNUM);
	metabuf = smgr_bulk_get_buf(bulk);
	pgm_init_metapage((Page) metabuf);
	meta = PgmPageGetMeta((Page) metabuf);
	meta->epsilon = index_epsilon(index);
	meta->n_keys = nkeys;
	meta->n_tids = ntids;

	if (nkeys > 0)				/* an empty base needs no model */
	{
		train_model(meta->epsilon, keys64, nkeys, meta, &segs);

		meta->model_start = blk;
		meta->model_pages = write_array(bulk, blk, PGM_PAGE_MODEL, segs, meta->n_segments,
										sizeof(PgmSegment), PGM_SEGS_PER_PAGE);
		blk += meta->model_pages;

		meta->key_start = blk;
		meta->key_pages = write_array(bulk, blk, PGM_PAGE_KEYS, keys, nkeys,
									  sizeof(PgmKeyEntry), PGM_KEYS_PER_PAGE);
		blk += meta->key_pages;

		meta->post_start = blk;
		meta->post_pages = write_array(bulk, blk, PGM_PAGE_POSTING, tids, ntids,
									   sizeof(ItemPointerData), PGM_TIDS_PER_PAGE);
		blk += meta->post_pages;
	}

	smgr_bulk_write(bulk, PGM_METAPAGE_BLKNO, metabuf, true);
	smgr_bulk_finish(bulk);

	result = palloc(sizeof(IndexBuildResult));
	result->heap_tuples = reltuples;
	result->index_tuples = ntids;
	return result;
}

/* Init fork of an unlogged index: just an empty metapage. */
void
pgm_buildempty(Relation index)
{
	BulkWriteState *bulk = smgr_bulk_start_rel(index, INIT_FORKNUM);
	BulkWriteBuffer buf = smgr_bulk_get_buf(bulk);

	pgm_init_metapage((Page) buf);
	PgmPageGetMeta((Page) buf)->epsilon = index_epsilon(index);
	smgr_bulk_write(bulk, PGM_METAPAGE_BLKNO, buf, true);
	smgr_bulk_finish(bulk);
}
