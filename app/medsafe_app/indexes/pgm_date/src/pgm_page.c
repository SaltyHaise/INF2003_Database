/*
 * pgm_page.c — page initialisation, validation and metapage access.
 */
#include "pgm.h"

#include "storage/bufmgr.h"
#include "utils/rel.h"

void
pgm_init_page(Page page, uint16 flags)
{
	PgmPageOpaque opaque;

	PageInit(page, BLCKSZ, sizeof(PgmPageOpaqueData));
	opaque = PgmPageGetOpaque(page);
	opaque->next = InvalidBlockNumber;
	opaque->count = 0;
	opaque->flags = flags;
}

/*
 * Record the entry count and move pd_lower to the end of the data, so the
 * page stays "standard": everything between pd_lower and pd_upper is a hole
 * that bulk-write and generic WAL may omit.
 */
void
pgm_set_count(Page page, uint16 count, Size entry_size)
{
	PgmPageGetOpaque(page)->count = count;
	((PageHeader) page)->pd_lower =
		(PageGetContents(page) - (char *) page) + count * entry_size;
}

void
pgm_check_page(Relation index, Page page, BlockNumber blkno, uint16 flags)
{
	if (PageIsNew(page) ||
		PageGetSpecialSize(page) != MAXALIGN(sizeof(PgmPageOpaqueData)) ||
		PgmPageGetOpaque(page)->flags != flags)
		ereport(ERROR,
				(errcode(ERRCODE_INDEX_CORRUPTED),
				 errmsg("index \"%s\" contains unexpected page at block %u",
						RelationGetRelationName(index), blkno),
				 errhint("Please REINDEX it.")));
}

void
pgm_init_metapage(Page page)
{
	PgmMetaPageData *meta;

	pgm_init_page(page, PGM_PAGE_META);
	meta = PgmPageGetMeta(page);
	memset(meta, 0, sizeof(PgmMetaPageData));
	meta->magic = PGM_MAGIC;
	meta->version = PGM_VERSION;
	meta->model_start = meta->key_start = meta->post_start = InvalidBlockNumber;
	meta->delta_head = meta->delta_tail = InvalidBlockNumber;
	((PageHeader) page)->pd_lower =
		(PageGetContents(page) - (char *) page) + sizeof(PgmMetaPageData);
}

/* Copy the metapage contents (taken under a share lock). */
void
pgm_read_meta(Relation index, PgmMetaPageData *meta)
{
	Buffer		buf = ReadBuffer(index, PGM_METAPAGE_BLKNO);
	Page		page;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	pgm_check_page(index, page, PGM_METAPAGE_BLKNO, PGM_PAGE_META);
	memcpy(meta, PgmPageGetMeta(page), sizeof(PgmMetaPageData));
	UnlockReleaseBuffer(buf);

	if (meta->magic != PGM_MAGIC || meta->version != PGM_VERSION ||
		meta->n_levels > PGM_MAX_LEVELS)
		ereport(ERROR,
				(errcode(ERRCODE_INDEX_CORRUPTED),
				 errmsg("index \"%s\" has an invalid pgm metapage",
						RelationGetRelationName(index))));
}
