/*
 * pgm.h — shared declarations for the pgm index access method.
 *
 * On-disk format (version 1), main fork, all standard pages (PageInit with
 * a PgmPageOpaqueData special area; data starts at PageGetContents and ends
 * at pd_lower, so bulk-write and generic WAL can skip the hole):
 *
 *   blk 0                       metapage (PgmMetaPageData)
 *   model_start .. +model_pages PGM segments (PgmSegment), all levels
 *   key_start   .. +key_pages   distinct keys, ascending (PgmKeyEntry)
 *   post_start  .. +post_pages  heap TIDs grouped by key (ItemPointerData)
 *   delta_head -> ... -> tail   entries inserted after build (PgmDeltaEntry)
 *
 * The base (model, keys, postings) is written once by ambuild and is
 * immutable afterwards except that VACUUM may invalidate posting TIDs.
 * Key i lives on block key_start + i / PGM_KEYS_PER_PAGE, and the TIDs of
 * key i are postings [keys[i].first_tid, keys[i+1].first_tid) (or n_tids
 * for the last key), so positions map to blocks by arithmetic alone.
 */
#ifndef PGM_H
#define PGM_H

#include "postgres.h"

#include "access/amapi.h"
#include "access/genam.h"
#include "nodes/execnodes.h"
#include "nodes/pathnodes.h"
#include "storage/bufpage.h"
#include "utils/date.h"

#include "pgm_model.h"

#define PGM_DEFAULT_EPSILON 64

#define PGM_MAGIC			0x50474D31	/* "PGM1" */
#define PGM_VERSION			1
#define PGM_METAPAGE_BLKNO	0
#define PGM_MAX_LEVELS		32

/* Page types (PgmPageOpaqueData.flags). */
#define PGM_PAGE_META		1
#define PGM_PAGE_MODEL		2
#define PGM_PAGE_KEYS		3
#define PGM_PAGE_POSTING	4
#define PGM_PAGE_DELTA		5

typedef struct PgmPageOpaqueData
{
	BlockNumber next;			/* delta pages: next in chain, else Invalid */
	uint16		count;			/* entries stored on this page */
	uint16		flags;			/* PGM_PAGE_* */
} PgmPageOpaqueData;

typedef PgmPageOpaqueData *PgmPageOpaque;

typedef struct PgmKeyEntry
{
	int32		key;			/* DateADT or int4 */
	uint32		first_tid;		/* index of this key's first posting */
} PgmKeyEntry;

typedef struct PgmDeltaEntry
{
	int32		key;			/* DateADT or int4 */
	ItemPointerData tid;		/* invalid once removed by VACUUM */
} PgmDeltaEntry;

typedef struct PgmMetaPageData
{
	uint32		magic;
	uint32		version;
	uint32		epsilon;		/* the epsilon the model was trained with */
	uint32		n_segments;		/* all levels, incl. sentinels */
	uint32		n_levels;		/* entries used in levels[] */
	BlockNumber model_start;
	BlockNumber model_pages;
	BlockNumber key_start;
	BlockNumber key_pages;
	BlockNumber post_start;
	BlockNumber post_pages;
	BlockNumber delta_head;		/* InvalidBlockNumber if no delta yet */
	BlockNumber delta_tail;
	uint32		n_keys;			/* distinct keys in the base */
	uint32		n_tids;			/* postings in the base */
	uint64		delta_count;	/* entries ever appended to the delta */
	int64		first_key;
	uint32		levels[PGM_MAX_LEVELS];
} PgmMetaPageData;

#define PGM_PAGE_CAPACITY \
	(BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - MAXALIGN(sizeof(PgmPageOpaqueData)))
#define PGM_SEGS_PER_PAGE	((uint32) (PGM_PAGE_CAPACITY / sizeof(PgmSegment)))
#define PGM_KEYS_PER_PAGE	((uint32) (PGM_PAGE_CAPACITY / sizeof(PgmKeyEntry)))
#define PGM_TIDS_PER_PAGE	((uint32) (PGM_PAGE_CAPACITY / sizeof(ItemPointerData)))
#define PGM_DELTA_PER_PAGE	((uint32) (PGM_PAGE_CAPACITY / sizeof(PgmDeltaEntry)))

#define PgmPageGetOpaque(page) ((PgmPageOpaque) PageGetSpecialPointer(page))
#define PgmPageGetMeta(page) ((PgmMetaPageData *) PageGetContents(page))

/* Parsed reloptions (WITH (epsilon = ...)). */
typedef struct PgmOptions
{
	int32		vl_len_;		/* varlena header (do not touch directly!) */
	int			epsilon;
} PgmOptions;

/* pgm_page.c */
extern void pgm_init_page(Page page, uint16 flags);
extern void pgm_set_count(Page page, uint16 count, Size entry_size);
extern void pgm_check_page(Relation index, Page page, BlockNumber blkno, uint16 flags);
extern void pgm_init_metapage(Page page);
extern void pgm_read_meta(Relation index, PgmMetaPageData *meta);

/* pgm_handler.c */
extern bytea *pgm_options(Datum reloptions, bool validate);
extern bool pgm_validate(Oid opclassoid);
extern void pgm_costestimate(PlannerInfo *root, IndexPath *path, double loop_count,
							 Cost *indexStartupCost, Cost *indexTotalCost,
							 Selectivity *indexSelectivity, double *indexCorrelation,
							 double *indexPages);

/* pgm_build.c */
extern IndexBuildResult *pgm_build(Relation heap, Relation index, IndexInfo *indexInfo);
extern void pgm_buildempty(Relation index);

/* pgm_insert.c */
extern bool pgm_insert(Relation index, Datum *values, bool *isnull, ItemPointer ht_ctid,
					   Relation heapRel, IndexUniqueCheck checkUnique,
					   bool indexUnchanged, IndexInfo *indexInfo);

/* pgm_scan.c */
extern IndexScanDesc pgm_beginscan(Relation index, int nkeys, int norderbys);
extern void pgm_rescan(IndexScanDesc scan, ScanKey keys, int nkeys,
					   ScanKey orderbys, int norderbys);
extern bool pgm_gettuple(IndexScanDesc scan, ScanDirection dir);
extern int64 pgm_getbitmap(IndexScanDesc scan, TIDBitmap *tbm);
extern void pgm_endscan(IndexScanDesc scan);

/* pgm_vacuum.c */
extern IndexBulkDeleteResult *pgm_bulkdelete(IndexVacuumInfo *info,
											 IndexBulkDeleteResult *stats,
											 IndexBulkDeleteCallback callback,
											 void *callback_state);
extern IndexBulkDeleteResult *pgm_vacuumcleanup(IndexVacuumInfo *info,
												IndexBulkDeleteResult *stats);

#endif							/* PGM_H */
