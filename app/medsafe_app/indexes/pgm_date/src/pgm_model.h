/*
 * pgm_model.h — C ABI around pgm::PGMIndex (third_party/PGM-index).
 *
 * The model is trained on the index's *distinct* keys (DateADT widened to
 * int64, strictly increasing) and maps a key to a window [lo, hi) of
 * positions in that sorted key array. The lower_bound position of any probe
 * key is guaranteed to lie in [lo, hi]; the caller must finish the search
 * with an exact comparison over its own copy of the keys.
 *
 * The model is persisted as plain data (n, first_key, segments, level
 * offsets) and reloaded with pgm_model_load(); no pointers are stored.
 *
 * Rules for callers inside PostgreSQL: these functions never call PostgreSQL
 * APIs and never throw. A PgmModel is allocated with C++ new and must be
 * released with pgm_model_free(), e.g. from a memory-context reset callback.
 */
#ifndef PGM_MODEL_H
#define PGM_MODEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PgmModel PgmModel;	/* opaque */

/* In C++, every entry point is noexcept: a stray exception terminates
 * instead of unwinding through PostgreSQL's C frames. */
#ifdef __cplusplus
#define PGM_NOEXCEPT noexcept
#else
#define PGM_NOEXCEPT
#endif

/* Return codes. */
#define PGM_OK            0
#define PGM_ERR_ARG       1     /* bad epsilon, empty/unsorted/duplicate keys */
#define PGM_ERR_NOMEM     2
#define PGM_ERR_CORRUPT   3     /* pgm_model_load: data fails structural checks */
#define PGM_ERR_INTERNAL  4     /* any other exception from the library */

/* On-disk segment; byte-identical to pgm::PGMIndex<int64_t,...>::Segment. */
typedef struct PgmSegment
{
	int64_t		key;
	float		slope;
	uint32_t	intercept;
} PgmSegment;

typedef struct PgmModelInfo
{
	uint64_t	n;				/* number of keys the model was built on */
	int64_t		first_key;
	uint32_t	epsilon;
	uint32_t	n_segments;		/* all levels, including sentinel segments */
	uint32_t	n_levels;		/* number of entries in levels[] (height + 1) */
	uint32_t	leaf_segments;	/* segments in the bottom level (stats only) */
	uint64_t	size_in_bytes;	/* library's own size estimate */
} PgmModelInfo;

/* Supported epsilon values: 16, 32, 64, 128, 256. */
int			pgm_epsilon_supported(int epsilon) PGM_NOEXCEPT;

/* Train on n >= 1 strictly increasing keys (all < INT64_MAX). */
int			pgm_model_build(int epsilon, const int64_t *keys, size_t n,
							PgmModel **out) PGM_NOEXCEPT;

/* Rebuild from exported data. Data is validated so a damaged page cannot
 * make search() read out of bounds; returns PGM_ERR_CORRUPT on failure. */
int			pgm_model_load(int epsilon, uint64_t n, int64_t first_key,
						   const PgmSegment *segments, size_t n_segments,
						   const uint32_t *levels, size_t n_levels,
						   PgmModel **out) PGM_NOEXCEPT;

void		pgm_model_info(const PgmModel *m, PgmModelInfo *info) PGM_NOEXCEPT;

/* Copy out info.n_segments segments and info.n_levels level offsets. */
void		pgm_model_export(const PgmModel *m, PgmSegment *segments,
							 uint32_t *levels) PGM_NOEXCEPT;

/* Window [*lo, *hi) of positions, 0 <= lo <= hi <= n. Never fails. */
void		pgm_model_search(const PgmModel *m, int64_t key,
							 size_t *lo, size_t *hi) PGM_NOEXCEPT;

void		pgm_model_free(PgmModel *m) PGM_NOEXCEPT;

const char *pgm_model_strerror(int code) PGM_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif							/* PGM_MODEL_H */
