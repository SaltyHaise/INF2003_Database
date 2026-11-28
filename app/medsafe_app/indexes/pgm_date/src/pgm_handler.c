/*
 * pgm_handler.c — access method handler, reloptions, opclass validation and
 * planner cost estimation.
 */
#include "pgm.h"

#include "access/amvalidate.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/reloptions.h"
#include "catalog/pg_amop.h"
#include "catalog/pg_amproc.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_opfamily.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "commands/vacuum.h"
#include "funcapi.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "fmgr.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "storage/bufmgr.h"
#include "utils/regproc.h"
#include "utils/rel.h"
#include "utils/selfuncs.h"
#include "utils/syscache.h"


#include "access/cmptype.h"
#include "access/stratnum.h"

PG_MODULE_MAGIC_EXT(.name = "pgm_date", .version = "1.0");

static relopt_kind pgm_relopt_kind;

/*
 * Strategies are btree's, so a unique pgm index can be the target of foreign
 * keys and ON CONFLICT: the planner and RI code ask the AM for its equality
 * strategy through these two callbacks.
 */
static CompareType
pgm_translate_strategy(StrategyNumber strategy, Oid opfamily)
{
	switch (strategy)
	{
		case BTLessStrategyNumber:
			return COMPARE_LT;
		case BTLessEqualStrategyNumber:
			return COMPARE_LE;
		case BTEqualStrategyNumber:
			return COMPARE_EQ;
		case BTGreaterEqualStrategyNumber:
			return COMPARE_GE;
		case BTGreaterStrategyNumber:
			return COMPARE_GT;
		default:
			return COMPARE_INVALID;
	}
}

static StrategyNumber
pgm_translate_cmptype(CompareType cmptype, Oid opfamily)
{
	switch (cmptype)
	{
		case COMPARE_LT:
			return BTLessStrategyNumber;
		case COMPARE_LE:
			return BTLessEqualStrategyNumber;
		case COMPARE_EQ:
			return BTEqualStrategyNumber;
		case COMPARE_GE:
			return BTGreaterEqualStrategyNumber;
		case COMPARE_GT:
			return BTGreaterStrategyNumber;
		default:
			return InvalidStrategy;
	}
}

void
_PG_init(void)
{
	pgm_relopt_kind = add_reloption_kind();
	add_int_reloption(pgm_relopt_kind, "epsilon",
					  "PGM error bound: 16, 32, 64, 128 or 256",
					  PGM_DEFAULT_EPSILON, 16, 256, AccessExclusiveLock);
}

PG_FUNCTION_INFO_V1(pgm_handler);

Datum
pgm_handler(PG_FUNCTION_ARGS)
{
	IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

	amroutine->amstrategies = 5;	/* <, <=, =, >=, > as in btree */
	amroutine->amsupport = 0;		/* keys (date or int4) are compared natively as int32 */
	amroutine->amoptsprocnum = 0;
	amroutine->amcanorder = false;	/* delta entries are unordered */
	amroutine->amcanorderbyop = false;
	amroutine->amcanhash = false;
	amroutine->amconsistentequality = false;
	amroutine->amconsistentordering = false;
	amroutine->amcanbackward = false;
	amroutine->amcanunique = true;	/* see pgm_insert.c */
	amroutine->amcanmulticol = false;
	amroutine->amoptionalkey = false;	/* so NULLs need not be indexed */
	amroutine->amsearcharray = false;
	amroutine->amsearchnulls = false;
	amroutine->amstorage = false;
	amroutine->amclusterable = false;
	amroutine->ampredlocks = false;	/* SSI falls back to relation locks */
	amroutine->amcanparallel = false;
	amroutine->amcanbuildparallel = false;
	amroutine->amcaninclude = false;
	amroutine->amusemaintenanceworkmem = false;
	amroutine->amsummarizing = false;
	amroutine->amparallelvacuumoptions = VACUUM_OPTION_NO_PARALLEL;
	amroutine->amkeytype = InvalidOid;

	amroutine->ambuild = pgm_build;
	amroutine->ambuildempty = pgm_buildempty;
	amroutine->aminsert = pgm_insert;
	amroutine->aminsertcleanup = NULL;
	amroutine->ambulkdelete = pgm_bulkdelete;
	amroutine->amvacuumcleanup = pgm_vacuumcleanup;
	amroutine->amcanreturn = NULL;
	amroutine->amcostestimate = pgm_costestimate;
	amroutine->amgettreeheight = NULL;
	amroutine->amoptions = pgm_options;
	amroutine->amproperty = NULL;
	amroutine->ambuildphasename = NULL;
	amroutine->amvalidate = pgm_validate;
	amroutine->amadjustmembers = NULL;
	amroutine->ambeginscan = pgm_beginscan;
	amroutine->amrescan = pgm_rescan;
	amroutine->amgettuple = pgm_gettuple;
	amroutine->amgetbitmap = pgm_getbitmap;
	amroutine->amendscan = pgm_endscan;
	amroutine->ammarkpos = NULL;
	amroutine->amrestrpos = NULL;
	amroutine->amestimateparallelscan = NULL;
	amroutine->aminitparallelscan = NULL;
	amroutine->amparallelrescan = NULL;
	amroutine->amtranslatestrategy = pgm_translate_strategy;
	amroutine->amtranslatecmptype = pgm_translate_cmptype;

	PG_RETURN_POINTER(amroutine);
}

bytea *
pgm_options(Datum reloptions, bool validate)
{
	static const relopt_parse_elt tab[] = {
		{"epsilon", RELOPT_TYPE_INT, offsetof(PgmOptions, epsilon)},
	};
	PgmOptions *opts;

	opts = (PgmOptions *) build_reloptions(reloptions, validate, pgm_relopt_kind,
										   sizeof(PgmOptions), tab, lengthof(tab));
	if (opts && validate && !pgm_epsilon_supported(opts->epsilon))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid value for pgm option \"epsilon\": %d", opts->epsilon),
				 errdetail("Valid values are 16, 32, 64, 128 and 256.")));
	return (bytea *) opts;
}

/*
 * The index ignores the operators' functions and compares keys as int32
 * (DateADT and int4 are both 4-byte integers), so an opclass is only valid
 * if every operator is exactly the same-type operator btree's date_ops or
 * int4_ops uses for the same strategy.
 */
bool
pgm_validate(Oid opclassoid)
{
	bool		result = true;
	HeapTuple	classtup;
	Form_pg_opclass classform;
	Oid			opfamilyoid;
	char	   *opclassname;
	Oid			keytype;
	Oid			btree_family;
	CatCList   *oprlist;
	CatCList   *proclist;
	bool		seen[6] = {false};

	classtup = SearchSysCache1(CLAOID, ObjectIdGetDatum(opclassoid));
	if (!HeapTupleIsValid(classtup))
		elog(ERROR, "cache lookup failed for operator class %u", opclassoid);
	classform = (Form_pg_opclass) GETSTRUCT(classtup);
	opfamilyoid = classform->opcfamily;
	opclassname = NameStr(classform->opcname);

	keytype = classform->opcintype;
	if (keytype == DATEOID)
		btree_family = get_opclass_family(DATE_BTREE_OPS_OID);
	else if (keytype == INT4OID)
		btree_family = get_opclass_family(INT4_BTREE_OPS_OID);
	else
	{
		ereport(INFO,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("pgm operator class \"%s\" must index type date or integer", opclassname)));
		btree_family = InvalidOid;
		result = false;
	}

	proclist = SearchSysCacheList1(AMPROCNUM, ObjectIdGetDatum(opfamilyoid));
	for (int i = 0; i < proclist->n_members; i++)
	{
		Form_pg_amproc procform = (Form_pg_amproc) GETSTRUCT(&proclist->members[i]->tuple);

		ereport(INFO,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("pgm operator family of \"%s\" contains support function %s, but pgm uses none",
						opclassname, format_procedure(procform->amproc))));
		result = false;
	}

	oprlist = SearchSysCacheList1(AMOPSTRATEGY, ObjectIdGetDatum(opfamilyoid));
	for (int i = 0; i < oprlist->n_members; i++)
	{
		Form_pg_amop oprform = (Form_pg_amop) GETSTRUCT(&oprlist->members[i]->tuple);
		int			strategy = oprform->amopstrategy;

		if (oprform->amoppurpose != AMOP_SEARCH ||
			strategy < 1 || strategy > 5 ||
			oprform->amoplefttype != keytype || oprform->amoprighttype != keytype ||
			!check_amop_signature(oprform->amopopr, BOOLOID, keytype, keytype) ||
			!OidIsValid(btree_family) ||
			get_op_opfamily_strategy(oprform->amopopr, btree_family) != strategy)
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("pgm operator family of \"%s\" contains invalid operator %s with strategy %d",
							opclassname, format_operator(oprform->amopopr), strategy),
					 errdetail("Only the btree date_ops or int4_ops operators for (date, date) or (integer, integer) are supported.")));
			result = false;
			continue;
		}
		seen[strategy] = true;
	}

	for (int s = 1; s <= 5; s++)
	{
		if (!seen[s])
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("pgm operator class \"%s\" is missing an operator for strategy %d",
							opclassname, s)));
			result = false;
		}
	}

	ReleaseCatCacheList(oprlist);
	ReleaseCatCacheList(proclist);
	ReleaseSysCache(classtup);
	return result;
}

/* Column correlation from pg_statistic, as btree uses it for one column. */
static double
column_correlation(PlannerInfo *root, IndexOptInfo *index)
{
	RangeTblEntry *rte;
	HeapTuple	tup;
	double		corr = 0.0;

	if (index->indexkeys[0] == 0)
		return 0.0;				/* expression index: no column stats */

	rte = planner_rt_fetch(index->rel->relid, root);
	tup = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(rte->relid),
						  Int16GetDatum(index->indexkeys[0]), BoolGetDatum(rte->inh));
	if (HeapTupleIsValid(tup))
	{
		AttStatsSlot sslot;

		if (get_attstatsslot(&sslot, tup, STATISTIC_KIND_CORRELATION, InvalidOid,
							 ATTSTATSSLOT_NUMBERS))
		{
			corr = sslot.numbers[0];
			free_attstatsslot(&sslot);
		}
		ReleaseSysCache(tup);
	}
	return corr;
}

/*
 * genericcostestimate covers selectivity, posting pages and per-tuple CPU.
 * On top of it we charge, per scan:
 *  - the two PGM lookups: model levels plus a binary search over a window of
 *    at most 2*epsilon+2 keys (CPU only; like btree upper levels, the model
 *    and key pages are assumed cached);
 *  - the delta chain, which every scan reads in full (page I/O plus one
 *    comparison per entry), so a bloated delta makes the index unattractive
 *    until REINDEX.
 */
void
pgm_costestimate(PlannerInfo *root, IndexPath *path, double loop_count,
				 Cost *indexStartupCost, Cost *indexTotalCost,
				 Selectivity *indexSelectivity, double *indexCorrelation,
				 double *indexPages)
{
	IndexOptInfo *index = path->indexinfo;
	GenericCosts costs = {0};
	double		search_cost = 0;
	double		delta_cost = 0;

	genericcostestimate(root, path, loop_count, &costs);

	if (!index->hypothetical)
	{
		Relation	irel = index_open(index->indexoid, NoLock);
		PgmMetaPageData meta;

		pgm_read_meta(irel, &meta);
		index_close(irel, NoLock);

		if (meta.n_keys > 0)
			search_cost = 2 * (meta.n_levels + ceil(log2(2.0 * meta.epsilon + 2))) *
				cpu_operator_cost;
		if (meta.delta_count > 0)
		{
			double		delta_pages = ceil((double) meta.delta_count / PGM_DELTA_PER_PAGE);

			delta_cost = delta_pages * costs.spc_random_page_cost +
				meta.delta_count * cpu_operator_cost;
		}
	}

	*indexStartupCost = costs.indexStartupCost + search_cost;
	*indexTotalCost = costs.indexTotalCost + costs.num_sa_scans * (search_cost + delta_cost);
	*indexSelectivity = costs.indexSelectivity;
	*indexCorrelation = column_correlation(root, index);
	*indexPages = costs.numIndexPages;
}

/*
 * pgm_index_stats(regclass): metapage counters, for tests and benchmarks.
 * EXECUTE is revoked from PUBLIC in the install script.
 */
PG_FUNCTION_INFO_V1(pgm_index_stats);

Datum
pgm_index_stats(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	PgmMetaPageData meta;
	BlockNumber nblocks;
	TupleDesc	tupdesc;
	Datum		values[11];
	bool		nulls[11] = {false};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	rel = relation_open(relid, AccessShareLock);
	if (rel->rd_rel->relkind != RELKIND_INDEX ||
		rel->rd_rel->relam != get_index_am_oid("pgm", false))
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not a pgm index", RelationGetRelationName(rel))));
	pgm_read_meta(rel, &meta);
	nblocks = RelationGetNumberOfBlocks(rel);
	relation_close(rel, AccessShareLock);

	values[0] = Int32GetDatum(meta.epsilon);
	values[1] = Int64GetDatum(meta.n_keys);
	values[2] = Int64GetDatum(meta.n_tids);
	values[3] = Int32GetDatum(meta.n_segments);
	values[4] = Int32GetDatum(meta.n_levels > 0 ? meta.n_levels - 1 : 0);
	values[5] = Int64GetDatum((int64) meta.n_segments * sizeof(PgmSegment));
	values[6] = Int64GetDatum(meta.model_pages);
	values[7] = Int64GetDatum(meta.key_pages);
	values[8] = Int64GetDatum(meta.post_pages);
	values[9] = Int64GetDatum(meta.delta_count);
	values[10] = Int64GetDatum(nblocks);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}
